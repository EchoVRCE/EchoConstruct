#include <algorithm>
#include "commands.hpp"
#include <ui/place_tools.hpp>
#include <cctype>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <echo/document-model/physics_tunables.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/kept_bakes.hpp>
#include <echo/persistence/patch_set.hpp>
#include <ui/object_names.hpp>
#include <ui/views.hpp>
#include <ui/zone_actions.hpp>

#include "frame_hooks.hpp"
#include "hierarchy_state.hpp"
#include "light_overlay.hpp"
#include "map_mistakes_ui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d),
            d.message);
    }
}

// New nodeids are scoped by the map's own name, so two maps made from one stock level never mint
// the same ids for their copies.
std::string key_scope(Shell& s) {
    const std::string& map_name = s.session().map_name();
    return map_name.empty() ? s.session().settings().level_name : map_name;
}

}  // namespace

// What the Hierarchy calls the object ("disc", "static mesh"), for the Undo label.
std::string kind_noun(Shell& s, const model::Document& doc, const model::Actor& actor) {
    const auto at = std::find_if(doc.actors.begin(), doc.actors.end(), [&](const model::Actor& a) { return a.id == actor.id; });
    if (at == doc.actors.end()) return {};
    const auto index = static_cast<u32>(at - doc.actors.begin());
    ui::ActorKind kind{};
    if (s.outline.size() == doc.actors.size() && s.outline_hierarchy == s.controller.counters().hierarchy_rebuilds) {
        kind = s.outline[index].kind;
    } else {
        ui::ActorOutline fresh;
        fresh.rebuild_for(s.controller);
        if (index >= fresh.size()) return {};
        kind = fresh[index].kind;
    }
    std::string noun(ui::actor_kind_name(kind));
    std::transform(noun.begin(), noun.end(), noun.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return noun;
}

void install_edit_ops(Shell& s) {
    // Before the first edit: without it each edit indexes the whole map again, several times.
    persist::register_doc_index_schema_once();
    ui::EditOps ops;
    ops.add = [&s](const model::Document& doc, ui::PaletteEntryId id, const Trs& at) {
        return author_content_add(s, doc, id, at);
    };
    ops.remove = [](const model::Document& doc, std::span<const ActorId> ids) {
        return persist::author_delete_and_unpin(doc, ids);
    };
    ops.duplicate = [&s](const model::Document& doc, std::span<const ActorId> ids) {
        return persist::author_duplicate(
            doc, ids, key_scope(s), [&s](const model::Actor& a) { return ui::copy_name_base(a, s.session().names()); },
            [&s, &doc](const model::Actor& a) { return kind_noun(s, doc, a); });
    };
    ops.add_template = [&s](const model::Document& doc, const persist::ActorTemplate& copy, const ui::Transform& at) {
        return persist::author_add(doc, copy, at, key_scope(s));
    };
    ops.palette_children = [&s](ui::PaletteEntryId id, const ui::Transform& at) { return content_children(s, id, at); };
    ops.palette_template = [](ui::PaletteEntryId id) { return content_template(id); };
    ops.palette_source = [](ui::PaletteEntryId id) { return content_source(id); };
    ops.grab_donor = [](const model::Actor& actor) { return content_grab_donor(actor); };
    ops.stock_template = [&s](const std::string& level, u64 model) { return content_stock_template(s, level, model); };
    ops.stock_level_of = [&s](u64 model) { return content_stock_level(s, model); };
    persist::set_stock_table_lookup([&s](std::string_view type_name) { return content_stock_table(s, type_name); });
    ops.reparent = [](const model::Document& doc, std::span<const ActorId> ids, ActorId parent) {
        return persist::author_reparent(doc, ids, parent);
    };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) {
        return persist::author_compound(std::move(parts), std::move(label));
    };
    s.controller.set_edit_ops(std::move(ops));
}

void add_spawn(Shell& s, model::gameplay::Team team) {
    if (!s.session().is_open()) return;
    cancel_drag(s);
    Trs at{};
    at.pos = viewport_centre_surface(s);
    const Status status = s.controller.add_spawn(team, at);
    report(s, status);
    if (status.ok()) frame_selection(s);
}

void add_missing_spawns(Shell& s) {
    if (!s.session().is_open()) return;
    cancel_drag(s);
    report(s, s.controller.add_missing_spawns(viewport_centre_surface(s)));
}

void restore_from_kit(Shell& s, const std::string& kit) {
    if (!s.session().is_open()) return;
    cancel_drag(s);
    report(s, s.controller.restore_from_kit(kit, viewport_centre_surface(s)));
}

void add_trigger_volume(Shell& s) {
    if (!s.session().is_open()) return;
    cancel_drag(s);
    Trs at{};
    at.pos = viewport_centre_surface(s);
    at.pos.y += ui::kTriggerVolumeHalf.y;   // resting on the surface rather than half buried in it
    report(s, s.controller.add_trigger_volume(at));
}

void add_teleport(Shell& s) {
    if (!s.session().is_open()) return;
    cancel_drag(s);
    Trs at{};
    at.pos = viewport_centre_surface(s);
    report(s, s.controller.add_teleport(at));
}

bool pick_blocked(const Shell& s, ActorId id) { return actor_hidden(s, id) || actor_locked(s, id); }

bool move_blocked(const Shell& s, ActorId id) { return actor_locked(s, id); }

namespace {

bool nothing_selected(const Shell& s) {
    const ui::Selection& selection = s.controller.selection();
    return selection.empty() && selection.lights().empty() && !selection.scene_object();
}

}  // namespace

void delete_selection(Shell& s) {
    if (!s.session().is_open() || nothing_selected(s)) return;
    cancel_drag(s);
    ui::EditorController& c = s.controller;
    // What the game can't do without stays; the rest of the selection goes.
    std::string                kept_note;
    const std::vector<ActorId> kept = c.validation().kept_by_delete(c.selection().actors());
    if (!kept.empty() && (kept.size() < c.selection().actors().size() || !c.selection().lights().empty())) {
        c.select(kept, ui::SelectMode::Remove);
        kept_note = kept.size() == 1 ? "One object stayed: the game needs its spawn point. "
                                     : std::to_string(kept.size()) + " objects stayed: the game needs their spawn points. ";
    }
    std::vector<ui::LostLink> links = links_to_objects(c, c.selection().actors());
    std::map<u64, std::string> gone;
    if (!links.empty()) {
        for (const ActorId id : c.selection().actors()) {
            if (const model::Actor* actor = model::find_actor(c.document(), id)) gone.emplace(static_cast<u64>(actor->nodeid), ui::shown_object_name(*actor));
        }
    }
    std::vector<ActorId> zones;
    for (const ActorId id : c.selection().actors()) {
        const model::Actor* actor = model::find_actor(c.document(), id);
        if (actor != nullptr && ui::zones::is_trigger_zone(*actor)) zones.push_back(id);
    }
    Status deleted;
    if (zones.empty()) {
        deleted = c.delete_selected();
    } else {
        ui::BatchScope step(c, "Delete", false);
        deleted = ui::zones::forget_zones(c, zones);
        if (deleted.ok()) deleted = c.delete_selected();
        if (deleted.ok()) step.commit();
    }
    report(s, deleted);
    // An object's parts are deleted with it.
    std::erase_if(links, [&](const ui::LostLink& link) { return model::find_actor(c.document(), link.user) == nullptr; });
    if (!deleted.ok()) return;
    if (links.empty()) {
        if (!kept_note.empty()) toast(s, LogLevel::Warning, kept_note);
        return;
    }
    const bool        several = links.front().gone != links.back().gone;
    const std::string text = kept_note + (several ? "Other objects used what you deleted. Check map lists them."
                                     : lost_link_text(links, gone.at(links.front().gone), [&](ActorId id) { return ui::shown_object_name(*model::find_actor(c.document(), id)); }));
    toast(s, LogLevel::Warning, text, {"Undo", [edit = c.edit_revision()](Shell& shell) {
        if (shell.controller.edit_revision() == edit) undo(shell);
        else toast(shell, LogLevel::Info, "The map has changed since. Press Ctrl+Z until the object is back.");
    }});
}

}  // namespace echo::shell
