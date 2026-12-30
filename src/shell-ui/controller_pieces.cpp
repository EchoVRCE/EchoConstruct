// Placing a piece: the objects, lights and folders of another map, with the user's own content they use.
#include <algorithm>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include <echo/document-model/nested_edit.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/resource_copy.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/audio_parts.hpp>
#include <ui/object_links.hpp>
#include <ui/own_piece.hpp>
#include <ui/script_export.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

// Something kept beside the Document that comes and goes with the placement's undo step.
class BesideStep final : public model::Command {
public:
    BesideStep(std::function<void()> put, std::function<void()> take, std::string label)
        : put_(std::move(put)), take_(std::move(take)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor&) override { put_(); }
    void        revert(model::DocumentEditor&) override { take_(); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof *this; }

private:
    std::function<void()> put_, take_;
    std::string           label_;
};

persist::AuthoredCommand beside(std::function<void()> put, std::function<void()> take, const std::string& label) {
    return {std::make_unique<BesideStep>(std::move(put), std::move(take), label), persist::JournaledCommand{"piece.beside", {}}};
}

template <class Failed>
Status why_of(const Failed& failed) {
    return Status(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

bool same_file(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
    using Bytes = std::istreambuf_iterator<char>;
    return left && right && std::equal(Bytes(left), Bytes(), Bytes(right), Bytes());
}

bool same_settings(const CustomSound& a, const CustomSound& b) {
    return a.volume_db == b.volume_db && a.positional_3d == b.positional_3d && a.max_distance_m == b.max_distance_m && a.loop == b.loop;
}

// `name`, then "name_2", "name_3"...
std::string numbered(const std::string& name, u32 attempt) { return attempt == 1 ? name : name + "_" + std::to_string(attempt); }

Status rename_sound_events(model::ComponentInstance& component, const std::unordered_map<u32, u32>& events) {
    const auto new_bits = [&](u64 bits) {
        const auto to = events.find(static_cast<u32>(bits));
        return to == events.end() ? bits : (bits & ~u64{0xFFFFFFFFu}) | to->second;
    };
    if (const std::optional<AmbientSoundFields> fields = ambient_sound_fields(component)) {
        const u32 event = static_cast<u32>(new_bits(fields->event));
        if (event != fields->event) {
            if (auto moved = with_ambient_sound_fields(component, {event, fields->audible_distance})) component = std::move(*moved);
        }
    }
    Result<model::NestedTable> table = model::read_nested(component, "soundsymdata");
    if (!table.has_value()) return {};   // not a script row
    bool changed = false;
    for (model::NestedRow& row : table.value().rows) {
        for (auto& [leaf, value] : row.leaves) {
            u64* bits = leaf == "value" ? std::get_if<u64>(&value.v) : nullptr;
            if (bits == nullptr || new_bits(*bits) == *bits) continue;
            *bits = new_bits(*bits);
            changed = true;
        }
    }
    if (!changed) return {};
    Result<model::ComponentInstance> written = model::write_nested(component, table.value());
    if (!written.has_value()) return why_of(written);
    component = std::move(written.value());
    return {};
}

void rename_records(ImportSource& source, const std::unordered_map<u64, u64>& renamed) {
    const auto rename = [&](u64& key) {
        if (const auto to = renamed.find(key); to != renamed.end()) key = to->second;
    };
    for (u64& mesh : source.meshes) rename(mesh);
    for (auto& [material, name] : source.materials) rename(material);
    for (std::vector<u64>& part : source.slots) {
        for (u64& material : part) rename(material);
    }
    for (FaceOverride& face : source.faces) rename(face.material);
}

std::string names_of(const model::Document& doc, std::span<const u64> keys) {
    std::string out;
    for (const u64 key : keys) {
        const bool material = std::ranges::any_of(doc.resources, [&](const model::Resource& r) {
            return r.kind == model::ResourceKind::MaterialEdit && static_cast<u64>(r.name) == key;
        });
        const bool model = std::ranges::any_of(doc.resources, [&](const model::Resource& r) {
            return r.kind == model::ResourceKind::ModelEdit && static_cast<u64>(r.name) == key;
        });
        out += (out.empty() ? "" : ", ")
               + foundation::id_name(key, material ? foundation::IdKind::Material : model ? foundation::IdKind::Model : foundation::IdKind::Asset);
    }
    return out;
}

bool links_to(const script::AuthoredGraph& graph, const std::unordered_set<u64>& nodeids) {
    bool found = false;
    visit_object_links(graph, [&](u64 nodeid) { found = found || nodeids.contains(nodeid); });
    return found;
}

// What the piece's object links resolve in: its own objects by their copies, any other by the one `doc` has.
model::Document link_targets(const model::Document& doc, std::span<const u64> objects, std::span<const ActorId> placed) {
    model::Document         links;
    std::unordered_set<u64> own;
    const auto              add = [&](ActorId id, u64 nodeid) {
        model::Actor target;
        target.id = id;
        target.nodeid = static_cast<ActorNameHash>(nodeid);
        links.actors.push_back(std::move(target));
    };
    for (std::size_t i = 0; i < placed.size(); ++i) {
        add(placed[i], objects[i]);
        own.insert(objects[i]);
    }
    for (const model::Actor& actor : doc.actors) {
        if (!own.contains(static_cast<u64>(actor.nodeid))) add(actor.id, static_cast<u64>(actor.nodeid));
    }
    std::ranges::sort(links.actors, {}, [](const model::Actor& a) { return static_cast<i64>(static_cast<u64>(a.nodeid)); });
    return links;
}

}  // namespace

// The sound here that is the piece's `sound`: one with the same content, else a new one, under a new name when taken.
Result<u32> EditorController::bring_sound(const CustomSoundSet& from, const CustomSound& sound, const std::string& label) {
    const std::filesystem::path wav = from.wav_path(sound);
    for (u32 attempt = 1;; ++attempt) {
        const std::string           name = numbered(sound.name, attempt);
        const std::filesystem::path file = session_.project_path().parent_path() / "sounds" / echo::path_from_utf8(name + ".wav");
        const bool                  same = same_file(wav, file);
        if (const CustomSound* held = session_.custom_sounds().find(name)) {
            if (same && same_settings(*held, sound)) return held->ids.event;
            continue;
        }
        std::error_code ec;
        if (!same && std::filesystem::exists(file, ec)) continue;
        Result<const CustomSound*> imported = import_custom_sound(wav, name);
        if (!imported.has_value()) return std::vector<Diagnostic>(imported.diagnostics().begin(), imported.diagnostics().end());
        (void)set_custom_sound(name, sound.volume_db, sound.positional_3d, sound.max_distance_m, sound.loop);

        const CustomSoundSet& now = session_.custom_sounds();
        const CustomSound     added = *now.find(name);
        const auto            put = [this, added, seed = now.bank_seed, id = now.bank_id, bank = now.bank_name] {
            CustomSoundSet& set = session_.custom_sounds();
            if (set.find(added.name) != nullptr) return;
            if (set.sounds.empty()) {
                set.bank_seed = seed;
                set.bank_id = id;
                set.bank_name = bank;
            }
            set.sounds.insert(std::ranges::upper_bound(set.sounds, added.name, {}, &CustomSound::name), added);
            session_.custom_sounds_changed();
            install_custom_sound_events(custom_sound_events(set));
        };
        const auto take = [this, name] {
            CustomSoundSet& set = session_.custom_sounds();
            std::erase_if(set.sounds, [&](const CustomSound& s) { return s.name == name; });
            if (set.sounds.empty()) {
                set.bank_seed.clear();
                set.bank_id = 0;
                set.bank_name = 0;
            }
            session_.custom_sounds_changed();
            install_custom_sound_events(custom_sound_events(set));
        };
        if (const Status kept = submit_command(beside(put, take, label), label); !kept.ok()) {
            take();
            return std::vector<Diagnostic>(kept.diagnostics().begin(), kept.diagnostics().end());
        }
        return added.ids.event;
    }
}

Status EditorController::place_piece(const OwnPiece& given, std::optional<Vec3> at, const std::string& label) {
    if (!ops_.add_template || !ops_.reparent) return refuse("UI.EDIT.UNAVAILABLE", "Placing objects is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (edit_locked()) return refuse_locked();
    if (given.objects.empty() && given.doc.lights.empty()) return refuse("UI.PIECE.EMPTY", "There is nothing in this piece.");
    if (!given.sounds.empty() && session_.project_path().empty()) {
        return refuse("UI.PIECE.SAVE_FIRST", "This brings sounds of your own, and they are kept beside your map's file. Save the map once, then do this again.");
    }
    const std::string map = edit_map_name();
    OwnPiece          piece = given;
    BatchScope        step(*this, label, false);   // every return before commit() takes all of it back out

    Result<persist::ResourceCopies> copies = persist::author_resource_copies(document(), piece.doc, label);
    if (!copies.has_value()) return why_of(copies);
    if (copies.value().command) {
        if (Status added = submit_command(std::move(*copies.value().command), label); !added.ok()) return added;
    }
    if (!copies.value().marks.empty()) {
        if (Status marked = submit_command(persist::author_derived_marks(document(), copies.value().marks, label), label); !marked.ok()) return marked;
    }
    const std::unordered_map<u64, u64>& assets = copies.value().renamed;

    std::unordered_map<u32, u32> sounds;   // event -> the same sound's event here
    for (const CustomSound& sound : piece.sounds.sounds) {
        const Result<u32> event = bring_sound(piece.sounds, sound, label);
        if (!event.has_value()) return why_of(event);
        if (event.value() != sound.ids.event) sounds.emplace(sound.ids.event, event.value());
    }

    // A script that names none of the piece's objects is shared with an equal one here; any other follows its own copies.
    struct NewScript {
        std::string           name;
        script::AuthoredGraph graph;   // its object links are the piece's nodeids
        std::string           id;      // of the text in the piece
    };
    std::vector<NewScript>             scripts;
    std::unordered_map<u64, u64>       script_keys;   // the scripts' asset and component names -> those here
    std::map<std::string, std::string> script_names;
    const std::unordered_set<u64>              members(piece.objects.begin(), piece.objects.end());
    const std::shared_ptr<script::GraphStore>& store = session_.graphs();
    for (const persist::ScriptGraphText& text : piece.graphs) {
        Result<script::AuthoredGraph> parsed = script::parse_graph(text.text);
        if (!parsed.has_value()) return why_of(parsed);
        script::AuthoredGraph graph = std::move(parsed.value());
        if (!sounds.empty() || !assets.empty()) {
            std::string                why;
            const script::NodeCatalog* catalog = script_catalog(&why);
            if (catalog == nullptr) return refuse("UI.PIECE.SCRIPTS", "The scripts could not be brought along (" + why + "), so nothing was placed.");
            std::size_t  renamed = 0;
            script::Edit heard = script::rename_sound_references(graph, *catalog, sounds, renamed);
            if (heard.graph) graph = std::move(*heard.graph);
            script::Edit named = script::rename_symbol_literals(graph, *catalog, assets, renamed);
            if (named.graph) graph = std::move(*named.graph);
        }
        const bool        own_links = links_to(graph, members);
        const std::string content = own_links ? std::string() : script::serialize(script::actor_refs_to_nodeids(script::actor_refs_from_nodeids(graph, document()), document()));
        std::string       name = text.name;
        bool              shared = false;
        for (u32 attempt = 2; const std::shared_ptr<const script::AuthoredGraph> held = store->get(name); ++attempt) {
            shared = !own_links && script::serialize(script::actor_refs_to_nodeids(*held, document())) == content;
            if (shared) break;
            name = numbered(text.name, attempt);
        }
        const Result<keys::MapScopedKey> was = script::script_asset_key(piece.map, text.name);
        const Result<keys::MapScopedKey> now = script::script_asset_key(map, name);
        if (!was.has_value()) return why_of(was);
        if (!now.has_value()) return why_of(now);
        script_keys[static_cast<u64>(was.value().hash)] = static_cast<u64>(now.value().hash);
        if (graph.instance.empty()) {
            script_keys[static_cast<u64>(script::script_component_name(text.name))] = static_cast<u64>(script::script_component_name(name));
        }
        script_names[text.name] = name;
        if (!shared) scripts.push_back({std::move(name), std::move(graph), script_id(text)});
    }
    for (const persist::MintedEvent& event : piece.events) {
        if (session_.project_events().find(event.hash) != nullptr) continue;
        const auto put = [this, event] { (void)session_.keep_step_event(event.name, event.hash); };
        const auto take = [this, event] { (void)session_.drop_step_event(event.hash); };
        if (Status kept = submit_command(beside(put, take, label), label); !kept.ok()) return kept;
    }

    const Result<CsNameHash> script_system = script::script_component_system();
    for (model::Actor& actor : piece.doc.actors) {
        if (!members.contains(static_cast<u64>(actor.nodeid))) continue;
        for (model::ComponentInstance& component : actor.components) {
            persist::rename_in(component, assets);
            if (!sounds.empty()) {
                if (Status renamed = rename_sound_events(component, sounds); !renamed.ok()) return renamed;
            }
            if (!script_system.has_value() || component.system != script_system.value()) continue;
            persist::rename_in(component, script_keys);
            const auto to = script_keys.find(static_cast<u64>(component.instance_name));
            if (to != script_keys.end()) component.instance_name = static_cast<Symbol64>(to->second);
        }
        std::ranges::stable_sort(actor.components, {}, [](const model::ComponentInstance& c) { return std::pair(c.system, c.instance_name); });
    }

    std::unordered_map<u64, std::size_t> index_of;
    for (std::size_t i = 0; i < piece.objects.size(); ++i) index_of.emplace(piece.objects[i], i);
    const auto member_index = [&](std::optional<ActorId> id) -> std::optional<std::size_t> {
        const model::Actor* actor = id ? model::find_actor(piece.doc, *id) : nullptr;
        const auto          found = actor != nullptr ? index_of.find(static_cast<u64>(actor->nodeid)) : index_of.end();
        return found != index_of.end() ? std::optional(found->second) : std::nullopt;
    };
    std::vector<ActorId>                    ids;
    std::vector<Transform>                  worlds;
    std::vector<std::optional<std::size_t>> parents;
    for (const u64 node : piece.objects) {
        const model::Actor* actor = model::find_actor_by_nodeid(piece.doc, static_cast<ActorNameHash>(node));
        if (actor == nullptr) return refuse("UI.PIECE.DAMAGED", "This piece's files are damaged: an object is missing. Save the piece again.");
        ids.push_back(actor->id);
        worlds.push_back(actor->transform);
        parents.push_back(member_index(actor->parent));
    }
    ActorClipboard lights;
    for (model::SceneLight light : piece.doc.lights) {
        const Result<Trs> world = model::light_world_pose(piece.doc, light);
        if (!world.has_value()) return why_of(world);
        persist::rename_in(light.row, assets);
        lights.lights.push_back({light, world.value(), member_index(light.attached_to)});
    }

    if (at) {   // the middle of the piece, at its lowest point, goes to `at`
        Vec3        sum{};
        f32         low = std::numeric_limits<f32>::max();
        std::size_t count = 0;
        const auto  take_in = [&](const Vec3& place) {
            sum.x += place.x;
            sum.z += place.z;
            low = std::min(low, place.y);
            ++count;
        };
        for (const Transform& world : worlds) take_in(world.pos);
        for (const ActorClipboard::Light& light : lights.lights) {
            if (!light.owner) take_in(light.world.pos);
        }
        const Vec3 aside{at->x - sum.x / static_cast<f32>(count), at->y - low, at->z - sum.z / static_cast<f32>(count)};
        const auto shift = [&](Vec3& place) {
            place.x += aside.x;
            place.y += aside.y;
            place.z += aside.z;
        };
        for (Transform& world : worlds) shift(world.pos);
        for (ActorClipboard::Light& light : lights.lights) shift(light.world.pos);
    }

    Status               told;
    std::vector<ActorId> placed;
    if (!ids.empty()) {
        const Result<std::vector<persist::ActorTemplate>> templates = importers::document_templates(piece.doc, ids, assets);
        if (!templates.has_value()) return why_of(templates);
        std::vector<const persist::ActorTemplate*> each;
        for (const persist::ActorTemplate& made : templates.value()) each.push_back(&made);
        std::vector<model::FeatureOrigin> origins = persist::origins_keyed_on(piece.doc, piece.objects);
        for (model::FeatureOrigin& origin : origins) {
            if (const auto to = script_names.find(origin.graph); to != script_names.end()) origin.graph = to->second;
        }
        const auto add_one = [&](std::size_t i) { return ops_.add_template(document(), *each[i], worlds[i]); };
        const auto keep_ids = [&](std::span<const ActorId> made, CommandId) {
            placed.assign(made.begin(), made.end());
            return Status{};
        };
        told = place_linked(each, add_one, parents, label, persist::source_level(piece.doc, piece.settings.level_name), keep_ids, origins);
        if (!told.ok()) return told;
    }

    const model::Document links = link_targets(document(), piece.objects, placed);
    for (NewScript& added : scripts) {
        auto graph = std::make_shared<const script::AuthoredGraph>(script::actor_refs_from_nodeids(std::move(added.graph), links));
        persist::AuthoredCommand command{std::make_unique<script::GraphEditCommand>(store, added.name, nullptr, std::move(graph), label),
                                         persist::JournaledCommand{std::string(kGraphEditKind), {}}};
        if (Status kept = submit_command(std::move(command), label); !kept.ok()) return kept;
        if (!is_known_script(added.id)) store->mark_by_others(added.name, std::move(added.id));
    }

    const std::size_t lights_before = document().lights.size();
    if (!lights.lights.empty()) {
        if (Status lit = apply_authored(author_pasted_lights(lights, placed), label); !lit.ok()) return lit;
    }

    // Where the models and pictures came from, for "Read the file again".
    ImportSources imports;
    for (ImportSource source : piece.imports) {
        rename_records(source, assets);
        if (std::ranges::find(import_sources_, source.meshes, &ImportSource::meshes) != import_sources_.end()) continue;
        const std::string name = source.name;
        for (u32 attempt = 2; std::ranges::find(import_sources_, source.name, &ImportSource::name) != import_sources_.end(); ++attempt) source.name = numbered(name, attempt);
        imports.push_back(std::move(source));
    }
    TextureSources textures;
    for (TextureSource source : piece.textures) {
        if (const auto to = assets.find(source.texture); to != assets.end()) source.texture = to->second;
        if (std::ranges::find(texture_sources_, source.texture, &TextureSource::texture) == texture_sources_.end()) textures.push_back(std::move(source));
    }
    if (!imports.empty() || !textures.empty()) {
        const auto put = [this, imports, textures] {
            import_sources_.insert(import_sources_.end(), imports.begin(), imports.end());
            texture_sources_.insert(texture_sources_.end(), textures.begin(), textures.end());
        };
        const auto take = [this, imports, textures] {
            std::erase_if(import_sources_, [&](const ImportSource& s) { return std::ranges::find(imports, s.name, &ImportSource::name) != imports.end(); });
            std::erase_if(texture_sources_, [&](const TextureSource& s) { return std::ranges::find(textures, s.texture, &TextureSource::texture) != textures.end(); });
        };
        if (Status kept = submit_command(beside(put, take, label), label); !kept.ok()) return kept;
    }
    step.commit();

    std::vector<LightId> placed_lights;
    for (std::size_t i = lights_before; i < document().lights.size(); ++i) placed_lights.push_back(document().lights[i].id);
    std::vector<u64> nodes;
    for (const ActorId id : placed) nodes.push_back(static_cast<u64>(model::find_actor(document(), id)->nodeid));

    // All folders in one edit: only one side edit can join the document step.
    std::vector<SceneSet> folders;
    std::vector<bool>     filed(nodes.size()), light_filed(placed_lights.size());
    for (const SceneSet& from : piece.folders) {
        SceneSet folder{from.name, from.colour, {}, {}, {}};
        for (const u64 node : from.members) {
            const auto member = index_of.find(node);
            if (member == index_of.end()) continue;
            folder.members.push_back(nodes[member->second]);
            filed[member->second] = true;
        }
        for (std::size_t i = 0; i < placed_lights.size(); ++i) {
            if (std::ranges::find(from.light_names, piece.doc.lights[i].name) == from.light_names.end()) continue;
            folder.lights.push_back(placed_lights[i]);
            light_filed[i] = true;
        }
        folders.push_back(std::move(folder));
    }
    if (!piece.title.empty() && nodes.size() + placed_lights.size() > 1) {
        SceneSet rest{piece.title, kPlainSetColour, {}, {}, {}};
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (!filed[i]) rest.members.push_back(nodes[i]);
        }
        for (std::size_t i = 0; i < placed_lights.size(); ++i) {
            if (!light_filed[i]) rest.lights.push_back(placed_lights[i]);
        }
        if (!rest.members.empty() || !rest.lights.empty()) folders.push_back(std::move(rest));
    }
    if (!folders.empty()) {
        for (const Diagnostic& d : add_folders(*this, std::move(folders)).diagnostics()) told.add(d);
    }
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (const auto own = piece.labels.find(piece.objects[i]); own != piece.labels.end()) set_label(nodes[i], own->second);
    }

    if (const std::string kept = names_of(piece.doc, copies.value().kept); !kept.empty()) {
        told.add({Severity::Info, "UI.PIECE.KEPT", "This map already has its own changes to " + kept + ", and they stay as they are.", {}, {}});
    }
    if (const std::string changed = names_of(piece.doc, copies.value().changed); !changed.empty()) {
        told.add({Severity::Info, "UI.PIECE.CHANGED", "Your changes to " + changed + " came along. They show everywhere this map uses it.", {}, {}});
    }
    return told;
}

}  // namespace echo::ui
