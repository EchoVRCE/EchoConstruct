// Copying objects and lights, and what a copy does about the scripts on it.
#include <algorithm>
#include <cctype>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/tables.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/door_opening.hpp>
#include <ui/gated_insert.hpp>
#include <ui/object_links.hpp>
#include <ui/session.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/views.hpp>
#include "publish_once.hpp"

namespace echo::ui {
namespace {

constexpr std::string_view kOwnScript = "UI.COPY.OWN_SCRIPT", kGameScript = "UI.COPY.GAME_SCRIPT";

template <class Answer>
std::vector<Diagnostic> why(const Answer& answer) {
    return {answer.diagnostics().begin(), answer.diagnostics().end()};
}

u64 script_asset(const model::ComponentInstance& row) {
    static const std::optional<FieldId> field = codecs::record_field_id(script::script_component_system().value(), "scriptasset");
    for (const auto& [id, value] : row.fields) {
        if (field && id == *field) {
            if (const u64* asset = std::get_if<u64>(&value.v)) return *asset;
        }
    }
    return 0;
}

// The objects a game script names, by node id; none while the script has not been read yet, or when it can't be.
const std::vector<u64>& game_script_links(u64 asset) {
    static const std::vector<u64>                     kUnknown;
    static std::unordered_map<u64, std::vector<u64>> known;
    if (const auto held = known.find(asset); held != known.end()) return held->second;
    const StockLifts lifts = stock_lift_results();
    const auto       lift = lifts.find(asset);
    if (lift == lifts.end() || !lift->second || lift->second->graph.empty()) return kUnknown;
    std::vector<u64>              links;
    Result<script::AuthoredGraph> graph = script::parse_graph(lift->second->graph);
    if (graph.has_value()) visit_object_links(graph.value(), [&](u64 nodeid) { links.push_back(nodeid); });
    return known.emplace(asset, std::move(links)).first->second;
}

struct UsedScript {
    std::string                                  name;
    std::shared_ptr<const script::AuthoredGraph> graph;
    std::unordered_set<u64>                      links;   // object ids
    std::string                                  base;    // what its copies are called, before the number
    bool                                         titled{};
    u32                                          next{2};

    std::string numbered(u32 n) const { return titled ? n == 1 ? base : base + " (" + std::to_string(n) + ")" : base + "_" + std::to_string(n); }
};

UsedScript used_script(const script::GraphStore& store, const model::Document& doc, const std::string& name) {
    UsedScript out{.name = name, .graph = store.get(name), .base = name};
    visit_object_links(*out.graph, [&](u64 id) { out.links.insert(id); });
    if (const std::optional<u64> asset = stock_graph_asset(name)) {   // its own name is an id
        out.base = script_display_name(doc, *asset);
        out.titled = true;
        out.next = 1;
        return out;
    }
    // A copy of "door_2" is "door_3", not "door_2_2".
    std::size_t end = name.size();
    while (end > 0 && std::isdigit(static_cast<unsigned char>(name[end - 1]))) --end;
    if (end < name.size() && end > 1 && name[end - 1] == '_' && store.get(name.substr(0, end - 1)) != nullptr) out.base = name.substr(0, end - 1);
    return out;
}

struct MoverScript {
    std::string                                  name;
    ActorId                                      host{};
    std::shared_ptr<const script::AuthoredGraph> graph;
};

// The scripts that only move `objects`.
std::vector<MoverScript> mover_scripts(const model::Document& doc, const script::GraphStore& store, std::string_view map, std::span<const ActorId> objects) {
    std::unordered_set<u64> ids;
    for (const ActorId id : objects) ids.insert(static_cast<u64>(id));
    std::vector<MoverScript> out;
    for (const script::Attached& on : script::attached_scripts(doc, store, map)) {
        const auto graph = on.graph ? store.get(*on.graph) : nullptr;
        if (graph && only_moves(*graph, ids)) out.push_back({*on.graph, on.actor, graph});
    }
    return out;
}

// The script without its steps that move `objects`; what ran after such a step now runs in its place. Null: it has none.
std::shared_ptr<const script::AuthoredGraph> without_steps_for(const script::AuthoredGraph& graph, const std::unordered_set<u64>& objects) {
    std::vector<u32> steps;
    for (const script::GraphNode& node : graph.nodes) {
        if (is_moving_step(node) && objects.contains(node.literals.at("actor").bits)) steps.push_back(node.id);
    }
    if (steps.empty()) return nullptr;
    script::AuthoredGraph joined = graph;
    for (const u32 step : steps) {
        const auto next = std::ranges::find(joined.links, step, &script::ExecLink::from);
        if (next == joined.links.end() || next->to == step) continue;
        const u32 after = next->to;
        for (script::ExecLink& link : joined.links) {
            if (link.to == step) link.to = after;
        }
    }
    return std::make_shared<const script::AuthoredGraph>(std::move(*script::remove_nodes(joined, steps).graph));
}

}  // namespace

std::string copy_note(std::span<const Diagnostic> diagnostics) {
    std::string out;
    for (const Diagnostic& d : diagnostics) {
        if (d.code == kOwnScript || d.code == kGameScript) out += (out.empty() ? "" : " ") + d.message;
    }
    return out;
}

Result<persist::AuthoredCommand> EditorController::author_removal(std::span<const ActorId> picked) {
    const std::shared_ptr<script::GraphStore>& store = session_.graphs();
    const Result<std::vector<ActorId>>         group = persist::duplicated_actors(document(), picked);
    if (!store || !group.has_value()) return ops_.remove(document(), picked);
    std::vector<ActorId>    ids(picked.begin(), picked.end());
    std::unordered_set<u64> objects;
    for (const ActorId id : group.value()) objects.insert(static_cast<u64>(id));
    for (const ActorId id : group.value()) {
        const std::optional<ActorId> zone = zone_only_for(*this, id, group.value());
        if (zone && objects.insert(static_cast<u64>(*zone)).second) ids.push_back(*zone);
    }
    Result<persist::AuthoredCommand> removed = ops_.remove(document(), ids);
    if (!removed.has_value()) return removed;

    const std::string                     label = "Delete", map = session_.export_map_name();
    std::vector<persist::AuthoredCommand> parts, edits;
    std::set<std::string>                 edited;
    for (const script::Attached& on : script::attached_scripts(document(), *store, map)) {
        const auto graph = on.graph ? store->get(*on.graph) : nullptr;
        if (!graph || !is_mover_script(*graph)) continue;
        std::shared_ptr<const script::AuthoredGraph> left;
        if (!only_moves(*graph, objects)) {
            left = without_steps_for(*graph, objects);
            if (left == nullptr) continue;
        } else if (!objects.contains(static_cast<u64>(on.actor))) {
            auto detach = script::ScriptAttachCommand::make(document(), on.actor, script::ScriptAttachCommand::Direction::Detach, map, *on.graph, graph->instance);
            if (!detach.has_value()) return why(detach);
            parts.push_back({std::move(detach.value()), persist::JournaledCommand{"script.attach", {}}});
        }
        if (!edited.insert(*on.graph).second) continue;
        edits.push_back({std::make_unique<script::GraphEditCommand>(store, *on.graph, graph, std::move(left), label), persist::JournaledCommand{std::string(kGraphEditKind), {}}});
    }
    if (edits.empty()) return removed;
    std::ranges::move(edits, std::back_inserter(parts));
    parts.push_back(std::move(removed.value()));
    return persist::author_compound(std::move(parts), label);
}

Status EditorController::give_own_scripts(std::span<const ObjectCopies> sets, const std::string& label) {
    const Result<CsNameHash>                   system = script::script_component_system();
    const std::shared_ptr<script::GraphStore>& store = session_.graphs();
    if (!system.has_value() || !store) return {};
    const model::DocumentEditor& editor = session_.commands().editor();
    const std::string            map = session_.export_map_name();

    std::optional<std::unordered_map<u64, std::string>> own;   // script asset -> its name; read when a copy runs a script at all
    const auto own_name = [&](u64 asset) -> const std::string* {
        if (!own) {
            own.emplace();
            for (const std::string& name : store->names()) {
                if (const Result<keys::MapScopedKey> key = script::script_asset_key(map, name); key.has_value()) own->emplace(static_cast<u64>(key.value().hash), name);
            }
        }
        const auto found = own->find(asset);
        return found != own->end() ? &found->second : nullptr;
    };
    std::vector<ActorId> own_named, game_named;   // the originals the scripts name, for the notes
    const auto           note = [](std::vector<ActorId>& named, ActorId id) {
        if (std::ranges::find(named, id) == named.end()) named.push_back(id);
    };

    std::map<std::string, UsedScript>                          used;
    std::unordered_map<u32, std::unordered_map<u64, u64>>      renamed;   // copy -> its script rows' old names and new ones
    std::unordered_map<u64, std::map<std::string, std::string>> scripts_of;   // copy's node id -> old script -> new
    std::vector<persist::AuthoredCommand>                      steps;
    std::vector<std::pair<ActorId, script::AuthoredGraph>>     movers;   // a moving copy and its script
    std::unordered_set<std::string>                            taken;
    std::size_t                                                sets_with_own = 0, scripts_made = 0;
    for (const ObjectCopies& set : sets) {
        std::unordered_map<u64, ActorId>              copy_of;
        std::map<std::string, std::vector<ActorId>> hosts;   // script -> the copies that run it
        std::unordered_set<u64>                       game_scripts;
        std::unordered_set<u32>                       seen;
        for (std::size_t i = 0; i < set.actors.size(); ++i) {
            copy_of.emplace(static_cast<u64>(set.originals[i]), set.actors[i]);
            const model::Actor* copy = seen.insert(static_cast<u32>(set.actors[i])).second ? editor.actor(set.actors[i]) : nullptr;
            if (copy == nullptr) continue;
            for (const model::ComponentInstance& row : copy->components) {
                if (row.system != system.value()) continue;
                const u64 asset = script_asset(row);
                if (const std::string* name = own_name(asset)) hosts[*name].push_back(copy->id);
                else game_scripts.insert(asset);
            }
        }
        for (const u64 asset : game_scripts) {
            const std::vector<u64>& links = game_script_links(asset);
            if (links.empty()) continue;
            for (const ActorId id : set.originals) {
                const model::Actor* original = editor.actor(id);
                if (original != nullptr && std::ranges::find(links, static_cast<u64>(original->nodeid)) != links.end()) note(game_named, id);
            }
        }
        const auto point_at_copies = [&copy_of](script::AuthoredGraph graph) {
            visit_object_links(graph, [&](u64& bits) {
                if (const auto to = copy_of.find(bits); to != copy_of.end()) bits = static_cast<u64>(static_cast<u32>(to->second));
            });
            return graph;
        };
        const auto moves = [&](ActorId copy) { return editor.actor(copy) != nullptr && is_mover(*editor.actor(copy)); };
        if (std::ranges::any_of(set.actors, moves)) {
            for (const MoverScript& mover : mover_scripts(document(), *store, map, set.originals)) {
                if (editor.actor(mover.host) == nullptr || copy_of.contains(static_cast<u64>(mover.host))) continue;   // on an original: its copy has it
                script::AuthoredGraph graph = point_at_copies(*mover.graph);
                if (std::ranges::none_of(set.originals, [&](ActorId id) { return editor.actor(id) != nullptr; })) {
                    steps.push_back({std::make_unique<script::GraphEditCommand>(store, mover.name, mover.graph, std::make_shared<const script::AuthoredGraph>(std::move(graph)), label),
                                     persist::JournaledCommand{std::string(kGraphEditKind), {}}});
                    continue;
                }
                graph.instance.clear();
                movers.emplace_back(*std::ranges::find_if(set.actors, moves), std::move(graph));
            }
        }
        bool own_here = false;
        for (const auto& [name, copies] : hosts) {
            UsedScript& script = used.try_emplace(name).first->second;
            if (!script.graph) script = used_script(*store, document(), name);
            std::vector<ActorId> named;
            for (const ActorId id : set.originals) {
                if (script.links.contains(static_cast<u64>(id))) named.push_back(id);
            }
            if (named.empty()) continue;

            script::AuthoredGraph graph = point_at_copies(*script.graph);
            const bool own_graph_name = graph.instance.empty();
            auto       written = std::make_shared<const script::AuthoredGraph>(std::move(graph));
            const auto store_step = [&](const std::string& as, std::shared_ptr<const script::AuthoredGraph> before) {
                steps.push_back({std::make_unique<script::GraphEditCommand>(store, as, std::move(before), written, label),
                                 persist::JournaledCommand{std::string(kGraphEditKind), {}}});
            };
            if (std::ranges::none_of(named, [&](ActorId id) { return editor.actor(id) != nullptr; })) {
                store_step(name, script.graph);
                continue;
            }
            std::string fresh = script.numbered(script.next++);
            while (store->get(fresh) != nullptr || taken.contains(fresh)) fresh = script.numbered(script.next++);
            const Result<keys::MapScopedKey> was = script::script_asset_key(map, name), now = script::script_asset_key(map, fresh);
            if (!was.has_value()) return Status(why(was));
            if (!now.has_value()) return Status(why(now));
            taken.insert(fresh);
            store_step(fresh, nullptr);
            for (const ActorId id : copies) {
                std::unordered_map<u64, u64>& names = renamed[static_cast<u32>(id)];
                names[static_cast<u64>(was.value().hash)] = static_cast<u64>(now.value().hash);
                if (own_graph_name) names[static_cast<u64>(script::script_component_name(name))] = static_cast<u64>(script::script_component_name(fresh));
                scripts_of[static_cast<u64>(editor.actor(id)->nodeid)][name] = fresh;
            }
            for (const ActorId id : named) {
                if (editor.actor(id) != nullptr) note(own_named, id);
            }
            own_here = true;
            ++scripts_made;
        }
        sets_with_own += own_here ? 1 : 0;
    }

    if (!renamed.empty()) {
        std::vector<u64> nodes;
        for (const auto& [node, names] : scripts_of) nodes.push_back(node);
        const std::vector<model::FeatureOrigin> before = persist::origins_keyed_on(document(), nodes);
        std::vector<model::FeatureOrigin>       stale, moved;
        for (const model::FeatureOrigin& origin : before) {
            const std::map<std::string, std::string>& names = scripts_of.at(origin.key);
            const auto                                to = names.find(origin.graph);
            if (to == names.end()) continue;
            stale.push_back(origin);
            moved.push_back(origin);
            moved.back().graph = to->second;
        }
        if (const Status rows = apply_authored(persist::author_rename_rows(document(), system.value(), renamed, label), "copy script"); !rows.ok()) return rows;
        if (std::optional<persist::AuthoredCommand> records = stale.empty() ? std::nullopt : persist::author_set_feature_origins(document(), moved, stale, label))
            steps.push_back(std::move(*records));
    }
    for (persist::AuthoredCommand& step : steps) {
        if (const Status kept = submit_command(std::move(step), label); !kept.ok()) return kept;
    }
    std::vector<ActorId> all_copies;
    for (const ObjectCopies& set : sets) all_copies.insert(all_copies.end(), set.actors.begin(), set.actors.end());
    for (auto& [copy, graph] : movers) {
        if (const Result<std::string> stored = detail::store_driver_graph(*this, *editor.actor(copy), std::move(graph), label); !stored.ok()) return Status(why(stored));
        if (const Status apart = separate_copied_door(*this, copy, all_copies, label); !apart.ok()) return apart;
    }

    Status     told;
    const auto names_of = [&](const std::vector<ActorId>& named) {
        const model::Actor& first = *editor.actor(named.front());
        const auto          label_of = labels_.find(static_cast<u64>(first.nodeid));
        const std::string   name = label_of != labels_.end() ? label_of->second : actor_label(first, session_.names());
        return named.size() == 1 ? name : name + " and " + std::to_string(named.size() - 1) + " more";
    };
    if (sets_with_own != 0) {
        const bool        one_each = scripts_made == sets_with_own;
        const std::string who = sets_with_own == 1 ? std::string("The copy got its own script") + (one_each ? "" : "s")
                                                   : std::to_string(sets_with_own) + " copies got their own scripts";
        const std::string because = !one_each ? ", because these work on " : sets_with_own == 1 ? ", because this one works on " : ", because the original's works on ";
        told.add({Severity::Info, std::string(kOwnScript), who + because + names_of(own_named) + ".", {}, {}});
    }
    if (!game_named.empty()) {
        told.add({Severity::Info, std::string(kGameScript),
                  "The copy runs a game script that still works on the original " + names_of(game_named)
                      + ". To give the copy its own script, undo this, press Make my own copy in the script, then copy again.", {}, {}});
    }
    return told;
}

Result<std::vector<EditorController::ObjectCopies>> EditorController::copy_objects(std::span<const CopySet> sets, const std::string& label) {
    const bool lights_only = std::ranges::all_of(sets, [](const CopySet& set) { return set.objects.empty(); });
    if (!ops_.duplicate && !lights_only) return why(refuse("UI.EDIT.UNAVAILABLE", "Duplicate is not available in this build."));
    if (!session_.is_open()) return why(refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing."));
    for (const CopySet& set : sets) {
        const bool placed = (set.object_places.empty() || set.object_places.size() == set.objects.size())
                            && (set.light_places.empty() || set.light_places.size() == set.lights.size());
        if (!placed) return why(refuse("UI.EDIT.BAD_ARGS", "Each copied object needs one place."));
    }
    std::optional<BatchScope> step;
    if (!session_.agent_group_open()) step.emplace(*this, label, false);

    Status                                       told;
    std::set<std::pair<std::string, std::string>> said;
    const auto                                   tell = [&](std::span<const Diagnostic> diagnostics) {
        for (const Diagnostic& d : diagnostics) {
            if (said.emplace(d.code, d.message).second) told.add(d);
        }
    };
    std::vector<ObjectCopies> made(sets.size());
    std::vector<ActorId>      every_copy;
    std::vector<LightId>      picked_lights;
    for (std::size_t first = 0, last = 0; first < sets.size(); first = last) {
        const std::vector<ActorId>& objects = sets[first].objects;
        while (last < sets.size() && sets[last].objects == objects) ++last;
        if (objects.empty()) continue;
        const Result<std::vector<ActorId>> originals = persist::duplicated_actors(document(), objects);
        if (!originals.has_value()) return why(originals);
        const std::size_t parts = originals.value().size();
        // Each edit also copies the copies made so far, so thousands of copies of one object take a dozen edits.
        std::vector<ActorId>                 sources = objects;
        std::unordered_map<u32, std::size_t> place_of;   // an original or a copy -> its place, counted through the sets
        for (std::size_t i = 0; i < parts; ++i) place_of.emplace(static_cast<u32>(originals.value()[i]), i);
        for (std::size_t done = first; done < last;) {
            const std::size_t now = std::min(done - first + 1, last - done);
            for (std::size_t n = done; n < done + now; ++n) {
                made[n].originals = originals.value();
                made[n].actors.resize(parts);
            }
            // sources: the originals, then the copies in as many sets as this edit still needs
            sources.resize(objects.size());
            for (std::size_t n = 0; n + 1 < now; ++n) sources.insert(sources.end(), made[first + n].actors.begin(), made[first + n].actors.end());
            const Result<std::vector<ActorId>> copied_from = persist::duplicated_actors(document(), sources);
            if (!copied_from.has_value()) return why(copied_from);
            const std::size_t before = document().actors.size();
            const Status      copied = apply_authored(ops_.duplicate(document(), sources), "duplicate");
            if (!copied.ok()) return why(copied);
            const auto& actors = document().actors;
            if (actors.size() != before + now * parts || copied_from.value().size() != now * parts) return why(refuse("UI.COPY.FAILED", "The objects were not copied."));
            for (std::size_t i = 0; i < now * parts; ++i) {
                const std::size_t place = place_of.at(static_cast<u32>(copied_from.value()[i]));
                made[done + place / parts].actors[place % parts] = actors[before + i].id;
            }
            for (std::size_t n = done; n < done + now; ++n)
                for (std::size_t i = 0; i < parts; ++i) place_of.emplace(static_cast<u32>(made[n].actors[i]), (n - first + 1) * parts + i);
            tell(copied.diagnostics());
            done += now;
        }
    }
    std::optional<PublishOnce> once;
    for (std::size_t n = 0; n < sets.size(); ++n) {
        const CopySet& set = sets[n];
        ObjectCopies&  out = made[n];
        std::unordered_map<u32, ActorId> copy_of;
        for (std::size_t i = 0; i < out.actors.size(); ++i) copy_of.emplace(static_cast<u32>(out.originals[i]), out.actors[i]);
        out.light_originals = lights_with(out.originals, set.lights);
        if (!out.light_originals.empty()) {
            if (!once) once.emplace(hold_publish_, [this] { publish_changes(); });
            Result<std::vector<LightId>> lights = duplicate_lights(out.light_originals, Vec3{}, copy_of);
            if (!lights.has_value()) return why(lights);
            out.lights = std::move(lights.value());
            tell(lights.diagnostics());
        }
        for (std::size_t i = 0; i < out.lights.size(); ++i) {   // one that only came along with its object is not picked
            if (std::ranges::find(set.lights, out.light_originals[i]) != set.lights.end()) picked_lights.push_back(out.lights[i]);
        }
        every_copy.insert(every_copy.end(), out.actors.begin(), out.actors.end());
    }
    once.reset();
    if (!every_copy.empty()) {
        const Status scripts = give_own_scripts(made, label);
        if (!scripts.ok()) return why(scripts);
        tell(scripts.diagnostics());
    }

    const model::DocumentEditor& editor = session_.commands().editor();
    std::vector<ActorId>         movers;
    std::vector<Trs>             poses;
    for (std::size_t n = 0; n < sets.size(); ++n) {
        const CopySet& set = sets[n];
        if (set.object_places.empty()) continue;
        std::unordered_map<u32, std::size_t> place_of;
        for (std::size_t i = 0; i < set.objects.size(); ++i) place_of.emplace(static_cast<u32>(set.objects[i]), i);
        for (std::size_t i = 0; i < made[n].originals.size(); ++i) {
            const model::Actor* original = editor.actor(made[n].originals[i]);
            const model::Actor* root = original;
            while (root != nullptr && !place_of.contains(static_cast<u32>(root->id))) root = root->parent ? editor.actor(*root->parent) : nullptr;
            if (root == nullptr) continue;
            const Trs& to = set.object_places[place_of.at(static_cast<u32>(root->id))];
            movers.push_back(made[n].actors[i]);
            poses.push_back(root == original ? to : follow_transform(root->transform, to, original->transform));
        }
    }
    if (!movers.empty()) {
        const Status moved = move_actors(movers, poses);
        if (!moved.ok()) return why(moved);
        tell(moved.diagnostics());
    }
    for (std::size_t n = 0; n < sets.size(); ++n) {
        const CopySet&                set = sets[n];
        const std::unordered_set<u32> copied = [&] {
            std::unordered_set<u32> ids;
            for (const ActorId id : made[n].originals) ids.insert(static_cast<u32>(id));
            return ids;
        }();
        for (std::size_t i = 0; i < set.light_places.size(); ++i) {
            const model::SceneLight* original = editor.light(set.lights[i]);
            const auto               at = std::ranges::find(made[n].light_originals, set.lights[i]);
            if (original == nullptr || at == made[n].light_originals.end()) continue;
            if (original->attached_to && copied.contains(static_cast<u32>(*original->attached_to))) continue;
            const Status moved = set_light_pose(made[n].lights[static_cast<std::size_t>(at - made[n].light_originals.begin())], set.light_places[i]);
            if (!moved.ok()) return why(moved);
            tell(moved.diagnostics());
        }
    }
    if (step) step->commit();

    select_box(every_copy, picked_lights, SelectMode::Replace);
    if (!every_copy.empty()) report_missing_references(every_copy, told);
    Result<std::vector<ObjectCopies>> out(std::move(made));
    for (const Diagnostic& d : told.diagnostics()) out.add(d);
    return out;
}

}  // namespace echo::ui
