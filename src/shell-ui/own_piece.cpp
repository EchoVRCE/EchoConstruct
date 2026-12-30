#include <ui/own_piece.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <sstream>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/resource_copy.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/project_sidecars.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/session.hpp>
#include <ui/sound_banks.hpp>
#include <ui/user_templates.hpp>
#include <ui/views.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kPieceFacts = "piece.tsv";
constexpr std::string_view kPieceMap = "piece.emk2";
constexpr std::string_view kPieceFormat = "1";

u64 g_own_pieces_revision = 0;   // UI thread only

Status refused(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

Status not_written(const fs::path& folder) {
    return refused("UI.PIECE.WRITE", "The piece could not be saved in " + echo::path_utf8(folder) + ". Check that the disk has room, then try again.");
}

// The objects and all that is under them, parents before children.
std::vector<const model::Actor*> with_children(const model::Document& doc, std::span<const ActorId> ids) {
    std::unordered_map<u32, const model::Actor*>              by_id;
    std::unordered_map<u32, std::vector<const model::Actor*>> children;
    for (const model::Actor& a : doc.actors) {
        by_id.emplace(static_cast<u32>(a.id), &a);
        if (a.parent) children[static_cast<u32>(*a.parent)].push_back(&a);
    }
    std::unordered_set<u32> chosen;
    for (const ActorId id : ids) chosen.insert(static_cast<u32>(id));
    const auto under_chosen = [&](const model::Actor& a) {
        std::unordered_set<u32> passed;
        for (auto up = a.parent; up && passed.insert(static_cast<u32>(*up)).second;) {
            if (chosen.contains(static_cast<u32>(*up))) return true;
            const auto parent = by_id.find(static_cast<u32>(*up));
            if (parent == by_id.end()) return false;
            up = parent->second->parent;
        }
        return false;
    };
    std::vector<const model::Actor*> out;
    std::unordered_set<u32>          taken;
    for (const ActorId id : ids) {
        const auto root = by_id.find(static_cast<u32>(id));
        if (root == by_id.end() || under_chosen(*root->second) || !taken.insert(static_cast<u32>(id)).second) continue;
        out.push_back(root->second);
        for (std::size_t at = out.size() - 1; at < out.size(); ++at) {
            const auto below = children.find(static_cast<u32>(out[at]->id));
            if (below == children.end()) continue;
            for (const model::Actor* child : below->second) {
                if (taken.insert(static_cast<u32>(child->id)).second) out.push_back(child);
            }
        }
    }
    return out;
}

std::string shown_name(const EditorController& c, const model::Actor& actor) {
    const auto own = c.editor_labels().find(static_cast<u64>(actor.nodeid));
    return own != c.editor_labels().end() ? own->second : actor_label(actor, c.session().names());
}

template <class Visit>
void visit_words(const script::AuthoredGraph& graph, Visit visit) {
    for (const script::GraphNode& node : graph.nodes) {
        for (const auto& [port, literal] : node.literals) visit(literal.bits);
    }
    for (const script::GraphVariable& variable : graph.variables) {
        if (variable.initial) visit(*variable.initial);
    }
}

void note_left_out(const EditorController& c, std::span<const model::Actor* const> objects, std::vector<std::string>& left_out) {
    const model::Document& doc = c.document();
    std::unordered_set<u64> screens, scripts, ruled;
    for (const model::CanvasFieldEdit& edit : doc.canvas_edits) screens.insert(edit.asset);
    for (const model::StockGraphEdits& edit : doc.stock_graph_edits) scripts.insert(edit.asset);
    for (const model::ScriptConstEdit& edit : doc.script_const_edits) scripts.insert(edit.asset);
    for (const model::VisObjectRule& rule : doc.vis_rules) ruled.insert(static_cast<u64>(rule.actor));
    std::unordered_set<u64> quest;
    for (const model::QuestActorOverride& own : doc.quest_overrides.actors) quest.insert(static_cast<u64>(own.actor));
    for (const model::Actor* actor : objects) {
        std::unordered_set<u64> screen, script;
        for (const model::ComponentInstance& component : actor->components) {
            persist::collect_names(component, screens, screen);
            persist::collect_names(component, scripts, script);
        }
        const std::string name = shown_name(c, *actor);
        if (!screen.empty()) left_out.push_back(name + ": your changes to its screen");
        if (!script.empty()) left_out.push_back(name + ": your changes to the game's script it runs");
        if (ruled.contains(static_cast<u64>(actor->nodeid))) left_out.push_back(name + ": when it can be seen");
        if (quest.contains(static_cast<u64>(actor->nodeid))) left_out.push_back(name + ": its Quest settings");
    }
}

std::vector<std::string> facts_named(const fs::path& path, std::string_view key) {
    std::vector<std::string> found;
    std::ifstream            in(path, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (line.size() > key.size() && line.starts_with(key) && line[key.size()] == '\t') found.push_back(line.substr(key.size() + 1));
    }
    return found;
}

std::string fact(const fs::path& path, std::string_view key) {
    std::vector<std::string> found = facts_named(path, key);
    return found.empty() ? std::string() : std::move(found.front());
}

std::string folder_name(std::string_view title) {
    std::string name;
    for (const char ch : title) {
        const bool bad = static_cast<unsigned char>(ch) < 32 || std::string_view("<>:\"/\\|?*").find(ch) != std::string_view::npos;
        name += bad ? '_' : ch;
    }
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back();
    // write_piece empties "<name>.part" and the Library skips it, so no piece may live there.
    if (name.size() >= 5 && _stricmp(name.c_str() + name.size() - 5, ".part") == 0) name += '_';
    return name.empty() ? std::string("piece") : name;
}

}  // namespace

OwnPiece take_piece(EditorController& c, std::span<const ActorId> ids, std::span<const LightId> lights) {
    const model::Document&                 doc = c.document();
    const EditorSession&                   session = c.session();
    const std::vector<const model::Actor*> objects = with_children(doc, ids);

    OwnPiece piece;
    note_left_out(c, objects, piece.left_out);
    piece.map = session.export_map_name();
    piece.settings = session.settings();
    std::unordered_set<u32> held;
    std::unordered_set<u64> held_nodes;
    std::vector<ActorId>    held_ids;
    for (const model::Actor* actor : objects) {
        held.insert(static_cast<u32>(actor->id));
        held_ids.push_back(actor->id);
        held_nodes.insert(static_cast<u64>(actor->nodeid));
        piece.objects.push_back(static_cast<u64>(actor->nodeid));
        if (const auto label = c.editor_labels().find(static_cast<u64>(actor->nodeid)); label != c.editor_labels().end()) piece.labels.insert(*label);
    }

    std::unordered_set<u64> own, used;
    for (const model::Resource& r : doc.resources) {
        if (persist::is_own_resource(r.kind)) own.insert(static_cast<u64>(r.name));
    }
    const auto use = [&](u64 key) {
        if (own.contains(key)) used.insert(key);
    };
    for (const model::Actor* actor : objects) {
        for (const model::ComponentInstance& component : actor->components) persist::collect_names(component, own, used);
    }
    if (!own.empty()) {
        for (const auto& slots : c.prop_material_slots(held_ids)) {
            for (const EditorController::PropMaterialSlot& slot : slots) {
                use(slot.root);
                use(slot.material);
                use(slot.named);
            }
        }
    }

    std::unordered_set<std::string_view> scripts;
    const script::GraphStore&            store = *session.graphs();
    std::vector<std::string>             names;
    for (const script::Attached& row : script::attached_scripts(doc, store, piece.map)) {
        if (row.graph && held.contains(static_cast<u32>(row.actor)) && std::ranges::find(names, *row.graph) == names.end()) names.push_back(*row.graph);
    }
    std::unordered_set<u64> events;
    for (const std::string& name : names) {
        scripts.insert(name);
        const std::shared_ptr<const script::AuthoredGraph> graph = store.get(name);
        piece.graphs.push_back({name, script::serialize(script::actor_refs_to_nodeids(*graph, doc))});
        visit_words(*graph, [&](u64 word) {
            use(word);
            const script::EventRef* event = session.project_events().find(word);
            if (event != nullptr && event->map_scoped && events.insert(word).second) piece.events.push_back({event->name, event->hash});
        });
    }
    note_own_scripts(store, piece.graphs);

    std::unordered_set<u32> played;
    for_each_sound_holder(doc, &store, [&](const SoundHolder& holder) {
        if (holder.actor != nullptr ? held.contains(static_cast<u32>(holder.actor->id)) : scripts.contains(holder.graph)) played.insert(static_cast<u32>(holder.bits));
    });
    const CustomSoundSet& sounds = session.custom_sounds();
    piece.sounds.project_dir = sounds.project_dir;
    for (const CustomSound& sound : sounds.sounds) {
        if (played.contains(sound.ids.event)) piece.sounds.sounds.push_back(sound);
    }
    if (!piece.sounds.empty()) {
        piece.sounds.bank_seed = sounds.bank_seed;
        piece.sounds.bank_id = sounds.bank_id;
        piece.sounds.bank_name = sounds.bank_name;
    }

    std::vector<model::SceneLight> kept_lights;
    std::unordered_set<u32>        light_ids;
    for (const model::SceneLight& light : doc.lights) {
        const bool attached = light.attached_to && held.contains(static_cast<u32>(*light.attached_to));
        if (!attached && std::ranges::find(lights, light.id) == lights.end()) continue;
        model::SceneLight copy = light;
        if (light.attached_to && !attached) {
            const Result<Trs> world = model::light_world_pose(doc, light);
            if (!world.has_value()) continue;
            copy.pose = world.value();
            copy.attached_to.reset();
        }
        persist::collect_names(copy.row, own, used);
        light_ids.insert(static_cast<u32>(light.id));
        kept_lights.push_back(std::move(copy));
    }

    for (const SceneSet& folder : scene_data(c).sets) {
        SceneSet part{folder.name, folder.colour, {}, {}, {}};
        for (const u64 node : folder.members) {
            if (held_nodes.contains(node)) part.members.push_back(node);
        }
        for (const model::SceneLight& light : kept_lights) {
            if (std::ranges::find(folder.lights, light.id) != folder.lights.end()) part.light_names.push_back(light.name);
        }
        if (!part.members.empty() || !part.light_names.empty()) piece.folders.push_back(std::move(part));
    }

    std::unordered_set<u32> kept;
    std::unordered_set<u64> kept_names;
    for (const model::Resource* r : persist::own_resources(doc, used)) {
        kept.insert(static_cast<u32>(r->id));
        kept_names.insert(static_cast<u64>(r->name));
    }
    for (const ImportSource& source : c.import_sources()) {
        if (std::ranges::any_of(source.meshes, [&](u64 mesh) { return kept_names.contains(mesh); })) piece.imports.push_back(source);
    }
    for (const TextureSource& source : c.texture_sources()) {
        if (kept_names.contains(source.texture)) piece.textures.push_back(source);
    }

    piece.doc = doc;
    std::erase_if(piece.doc.resources, [&](const model::Resource& r) { return persist::is_own_resource(r.kind) && !kept.contains(static_cast<u32>(r.id)); });
    std::erase_if(piece.doc.derived_marks, [&](const model::DerivedMark& mark) { return !kept_names.contains(static_cast<u64>(mark.name)); });
    piece.doc.lights = std::move(kept_lights);
    piece.doc.script_const_edits.clear();
    piece.doc.canvas_edits.clear();
    piece.doc.stock_graph_edits.clear();
    piece.doc.vis_rules.clear();
    piece.doc.quest_overrides = {};
    piece.doc.damaged_feature_origins.clear();
    return piece;
}

Status write_piece(const OwnPiece& piece, const fs::path& folder) {
    std::error_code ec;
    if (fs::exists(folder, ec)) return refused("UI.PIECE.TAKEN", "There is already a piece with that name. Pick another name.");
    // Written beside its place and renamed whole, so the Library never reads half a piece.
    fs::path part = folder;
    part += ".part";
    fs::remove_all(part, ec);
    fs::create_directories(part, ec);
    if (ec) return not_written(folder);
    const auto give_up = [&](Status why) {
        std::error_code ignored;
        fs::remove_all(part, ignored);
        return why;
    };
    const fs::path project = part / kPieceMap;
    Status status = persist::save(piece.doc, piece.settings, {}, model::CarriedSet{}, piece.graphs, project, std::nullopt, std::string_view{}, {}, piece.events);
    if (!status.ok()) return give_up(status);

    CustomSoundSet sounds = piece.sounds;
    for (CustomSound& sound : sounds.sounds) {
        const fs::path from = piece.sounds.wav_path(sound);
        sound.file = "sounds/" + sound.name + ".wav";
        const fs::path to = part / echo::path_from_utf8(sound.file);
        fs::create_directories(to.parent_path(), ec);
        if (!fs::copy_file(from, to, ec)) {
            return give_up(refused("UI.PIECE.SOUND", "The sound " + sound.name + " could not be read from " + echo::path_utf8(from) + ", so the piece was not saved."));
        }
    }
    std::ofstream scene(scene_data_path(project), std::ios::binary | std::ios::trunc);
    write_scene_data(scene, {{}, piece.folders, {}});
    std::ofstream facts(part / kPieceFacts, std::ios::binary | std::ios::trunc);
    facts << "format\t" << kPieceFormat << "\ntitle\t" << piece.title << "\nmap\t" << piece.map << "\nobjects\t";
    for (const u64 node : piece.objects) facts << node << ' ';
    facts << '\n';
    for (const std::string& line : piece.left_out) facts << "left_out\t" << line << '\n';
    if (!scene.flush() || !facts.flush() || !write_custom_sounds(project, sounds) || !write_import_sources(project, piece.imports)
        || !write_texture_sources(project, piece.textures) || !write_project_labels(project, piece.labels)) {
        scene.close();
        facts.close();
        return give_up(not_written(folder));
    }
    scene.close();
    facts.close();
    fs::rename(part, folder, ec);
    return ec ? give_up(not_written(folder)) : status;
}

Result<OwnPiece> read_piece(const fs::path& folder) {
    const auto failed = [](const Status& why) { return Result<OwnPiece>(std::vector<Diagnostic>(why.diagnostics().begin(), why.diagnostics().end())); };
    const fs::path facts = folder / kPieceFacts;
    if (fact(facts, "format") != kPieceFormat) {
        return failed(refused("UI.PIECE.NEWER", "This piece was saved by a newer EchoConstruct, or its files are damaged. Update this editor, or save the piece again."));
    }
    const fs::path                project = folder / kPieceMap;
    Result<persist::LoadedProject> loaded = persist::load(project);
    if (!loaded.has_value()) return Result<OwnPiece>(std::vector<Diagnostic>(loaded.diagnostics().begin(), loaded.diagnostics().end()));
    Result<std::vector<persist::ScriptGraphText>> graphs = persist::read_script_graphs(project);
    if (!graphs.has_value()) return Result<OwnPiece>(std::vector<Diagnostic>(graphs.diagnostics().begin(), graphs.diagnostics().end()));
    Result<std::vector<persist::MintedEvent>> events = persist::read_minted_events(project);
    if (!events.has_value()) return Result<OwnPiece>(std::vector<Diagnostic>(events.diagnostics().begin(), events.diagnostics().end()));

    OwnPiece piece;
    piece.title = fact(facts, "title");
    piece.map = fact(facts, "map");
    piece.left_out = facts_named(facts, "left_out");
    std::istringstream nodes(fact(facts, "objects"));
    for (u64 node{}; nodes >> node;) piece.objects.push_back(node);
    piece.doc = std::move(loaded.value().doc);
    piece.settings = std::move(loaded.value().settings);
    piece.graphs = std::move(graphs.value());
    if (is_earlier_project(project)) note_own_scripts(script::GraphStore{}, piece.graphs);
    piece.events = std::move(events.value());
    piece.sounds = read_custom_sounds(project);
    piece.imports = read_import_sources(project);
    piece.textures = read_texture_sources(project);
    piece.labels = read_project_labels(project);
    std::ifstream     scene(scene_data_path(project), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(scene)), std::istreambuf_iterator<char>());
    piece.folders = parse_scene_data(text).sets;
    return piece;
}

fs::path own_pieces_dir() {
    const fs::path templates = user_templates_dir();
    return templates.empty() ? fs::path() : templates.parent_path() / "pieces";
}

fs::path copied_piece_dir(u64 copy_id) {
    std::error_code ec;
    const fs::path  temp = fs::temp_directory_path(ec);
    return ec ? fs::path() : temp / "EchoConstruct" / "copied" / std::to_string(copy_id);
}

void keep_copied_piece(std::shared_ptr<const OwnPiece> piece, u64 copy_id) {
    const fs::path folder = copied_piece_dir(copy_id);
    if (folder.empty()) return;
    std::thread([piece = std::move(piece), folder] {
        std::error_code       ec;
        std::vector<fs::path> old;   // copies nobody pasted within a day
        for (fs::directory_iterator it(folder.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code unread;
            const auto      written = fs::last_write_time(it->path(), unread);
            if (!unread && fs::file_time_type::clock::now() - written > std::chrono::hours(24)) old.push_back(it->path());
        }
        for (const fs::path& path : old) fs::remove_all(path, ec);
        (void)write_piece(*piece, folder);   // a paste that finds none rebuilds from the game's files
    }).detach();
}

std::vector<SavedPiece> own_pieces() {
    std::vector<SavedPiece> out;
    std::error_code         ec;
    for (fs::directory_iterator it(own_pieces_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".part") continue;
        // A damaged piece is listed under its folder's name; placing it says what is wrong.
        std::string title = fact(it->path() / kPieceFacts, "title");
        if (title.empty()) title = echo::path_utf8(it->path().filename());
        if (std::error_code missing; fs::exists(it->path() / kPieceMap, missing)) out.push_back({std::move(title), it->path()});
    }
    std::ranges::sort(out, {}, &SavedPiece::title);
    return out;
}

Status save_own_piece_as(const OwnPiece& piece, std::string_view title) {
    const fs::path dir = own_pieces_dir();
    if (dir.empty()) return refused("UI.PIECE.NO_FOLDER", "Windows gave no folder to keep your pieces in, so it was not saved.");
    OwnPiece named = piece;
    named.title = title;
    ++g_own_pieces_revision;
    return write_piece(named, dir / echo::path_from_utf8(folder_name(title)));
}

Status delete_own_piece(const SavedPiece& piece) {
    std::error_code ec;
    if (piece.folder.parent_path() != own_pieces_dir() || !fs::exists(piece.folder / kPieceMap, ec)) return {};
    ++g_own_pieces_revision;
    fs::remove_all(piece.folder, ec);
    if (ec) return refused("UI.PIECE.DELETE", piece.title + " could not be deleted: " + ec.message());
    return {};
}

u64 own_pieces_revision() noexcept { return g_own_pieces_revision; }

}  // namespace echo::ui
