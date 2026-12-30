#include "map_mistakes_ui.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <echo/codecs/placement_model.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/app_jobs.hpp>
#include <ui/collision_overlay.hpp>
#include <ui/controller.hpp>
#include <ui/finding_producers.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_copy.hpp>
#include <ui/object_links.hpp>
#include <ui/object_names.hpp>
#include <ui/settled_work.hpp>
#include <ui/stock_level_cache.hpp>
#include <ui/stock_scripts.hpp>

namespace echo::agent { std::string script_map_name(const ui::EditorController&); }

namespace echo::shell {
const ui::EditorController* producer_controller();   // producer_context.cpp

namespace {

constexpr std::string_view kUnknownObject = "an object";

struct Found {
    std::vector<ui::LostLink>  links;
    std::vector<ui::Misplaced> misplaced;
    const model::Document*     stock{};    // kept for the whole run of the editor (kit_source)
    std::vector<Diagnostic>    refusals;   // why an export would stop at its first steps
    std::string                crash;      // what a check threw; the rest may be missing then
    bool                       same_as(const Found& other) const {
        const auto same_refusal = [](const Diagnostic& a, const Diagnostic& b) { return a.code == b.code && a.subject == b.subject && a.message == b.message; };
        return stock == other.stock && crash == other.crash && links == other.links && std::ranges::equal(refusals, other.refusals, same_refusal)
            && std::ranges::equal(misplaced, other.misplaced, [](const ui::Misplaced& a, const ui::Misplaced& b) {
                   return a.mistake == b.mistake && a.actor == b.actor && a.other == b.other;
               });
    }
};

struct Stamp {
    u64         document{}, edits{}, graphs{}, side_edits{}, files{};
    std::string map_name;
    bool        template_unread{};   // its file may be made while the map is open
    bool        operator==(const Stamp&) const = default;
};

Stamp stamp_of(const ui::EditorController& c, const script::GraphStore* graphs) {
    return {c.document_generation(), c.edit_revision(), graphs != nullptr ? graphs->revision() : 0, c.counters().side_edits,
            c.session().file_edits_revision(), c.session().export_map_name(), ui::template_unread(c.session())};
}

struct Check {
    ui::SettledWork<Stamp, Found> work;
    ui::MapCopy                   copy{ui::MapCopy::After::Kept};
    std::shared_ptr<const Found>  shown;
    u64                           document{}, generation{};
};

Check& check() {
    static Check state;
    return state;
}

std::vector<ui::GraphOnObject> graphs_on_objects(const ui::EditorController& c) {
    std::vector<ui::GraphOnObject> out;
    const auto                     store = c.session().graphs();
    if (!store) return out;
    for (const script::Attached& on : script::attached_scripts(c.document(), *store, agent::script_map_name(c))) {
        if (!on.graph) continue;
        const auto graph = store->get(*on.graph);
        if (!graph) continue;
        // An open map's scripts name an object by its id in the editor. A deleted one keeps that id, so it still counts as gone.
        auto by_nodeid = std::make_shared<script::AuthoredGraph>(*graph);
        ui::visit_object_links(*by_nodeid, [&](u64& bits) {
            if (const model::Actor* actor = model::find_actor(c.document(), static_cast<ActorId>(static_cast<u32>(bits)))) bits = static_cast<u64>(actor->nodeid);
        });
        // A game script may name an object of another level this way.
        if (!ui::stock_graph_asset(*on.graph)) ui::link_object_symbols(*by_nodeid);
        out.emplace_back(on.actor, std::move(by_nodeid));
    }
    return out;
}

std::shared_ptr<const Found> look(const ui::EditorController::ShippedCollisionInput& input, const ui::EditorController::TemplateGap& gap, bool template_unread,
                                  std::span<const ui::GraphOnObject> graphs) {
    auto                   found = std::make_shared<Found>();
    const model::Document& doc = *input.document;
    const auto             poses = codecs::import_pose_map(doc);
    const bool             blank = !gap.source.empty() || template_unread;
    found->stock = ui::stock_to_compare(doc, input.corpus, input.level, gap, template_unread);
    found->links = ui::lost_links(doc, found->stock, graphs, gap.missing);
    found->misplaced = ui::misplaced(doc, {poses ? &*poses : nullptr, blank, [&] { return ui::read_shipped_collision(input).solver; }});
    return found;
}

std::shared_ptr<const Found> look_over(const ui::EditorController::ShippedCollisionInput& input, const ui::ExportCheckInput& exported,
                                       const ui::EditorController::TemplateGap& gap, bool template_unread, std::span<const ui::GraphOnObject> graphs) {
    auto found = std::make_shared<Found>();
    try {
        found->refusals = ui::export_refusals(exported);
        Found looked = *look(input, gap, template_unread, graphs);
        looked.refusals = std::move(found->refusals);
        *found = std::move(looked);
    } catch (const std::exception& e) {
        found->crash = std::string("Check map: ") + e.what();
    }
    return found;
}

void forget_other_map(Check& state, u64 document) {
    if (state.document == document) return;
    state.work.clear();
    state.shown.reset();
    state.document = document;
    ++state.generation;
}

u64 tick(const ui::ProducerContext& context) {
    Check&                      state = check();
    const ui::EditorController* c = producer_controller();
    if (c == nullptr || !c->session().is_open()) return state.generation;
    const Stamp stamp = stamp_of(*c, context.graphs);
    forget_other_map(state, stamp.document);
    const std::shared_ptr<const Found>& found = state.work.tick(stamp, std::chrono::steady_clock::now(), [&] {
        auto input = state.copy.next_input(*c, stamp.edits);
        if (!input) return std::future<std::shared_ptr<const Found>>();
        auto exported = ui::export_check_input(c->session(), input->document);
        return ui::app_async([input = std::move(*input), exported = std::move(exported), gap = c->template_gap(), unread = stamp.template_unread, graphs = graphs_on_objects(*c)] {
            return look_over(input, exported, gap, unread, graphs);
        });
    });
    if (found && found != state.shown) {
        if (!state.shown || !found->same_as(*state.shown)) ++state.generation;
        state.shown = found;
    }
    return state.generation;
}

ui::PreflightFinding& add_finding(std::vector<ui::PreflightFinding>& add, std::string code, std::string message, std::vector<ActorId> actors) {
    ui::PreflightFinding& f = add.emplace_back();
    f.severity = Severity::Warning;
    f.code = std::move(code);
    f.message = std::move(message);
    f.actors = std::move(actors);
    f.fix = ui::PreflightFix::SelectAndFrame;
    f.fix_label = "Show";
    f.go_to = "Select";
    return f;
}

std::string gone_name(const Found& found, u64 nodeid, const ui::NameTable& names) {
    if (found.stock != nullptr) {
        const auto was = std::ranges::find(found.stock->actors, nodeid, [](const model::Actor& a) { return static_cast<u64>(a.nodeid); });
        if (was != found.stock->actors.end()) {
            if (const std::string name = ui::engine_name(*was, names); !name.empty()) return ui::plain_object_name(name);
        }
    }
    return std::string(kUnknownObject);
}

std::string misplaced_text(const ui::Misplaced& m, const std::string& name, const std::string& other) {
    switch (m.mistake) {
        case ui::PlaceMistake::OutsideLevel:
            return name + (m.piece == ui::Piece::Spawn ? " is outside the level, so players who start there can't get in."
                                                       : " is outside the level, so no player can reach it.");
        case ui::PlaceMistake::InWall: return name + " is inside something solid, so players who start there are stuck.";
        case ui::PlaceMistake::KillZone: return name + " is inside " + other + ", so players die as soon as they start there.";
        case ui::PlaceMistake::SamePlace: return name + " is in the same place as " + other + ", so two players start inside each other.";
        case ui::PlaceMistake::FacesAway: return name + " faces away from the other goal, so throws from the field hit its back.";
    }
    return {};
}

// The objects a refusal names: by their own name, or by the model they show.
std::vector<ActorId> objects_named(const model::Document& doc, const std::string& subject) {
    std::vector<ActorId> out;
    if (subject.empty()) return out;
    for (const model::Actor& actor : doc.actors) {
        const auto shows = [&](std::optional<u64> model) { return model && std::to_string(*model) == subject; };
        if (actor.name == subject || shows(importers::static_model_of(actor)) || shows(ui::imported_movable_model(doc, actor))) out.push_back(actor.id);
    }
    return out;
}

void add_refusals(const Found& found, const ui::ProducerInput& in, std::vector<ui::PreflightFinding>& add) {
    const auto nowhere_to_go = [](ui::PreflightFinding& f) {
        f.fix = ui::PreflightFix::None;
        f.fix_label.clear();
        f.go_to.clear();
    };
    if (!found.crash.empty()) nowhere_to_go(add_finding(add, "MAP.CHECK.FAILED", found.crash, {}));
    for (const Diagnostic& d : found.refusals) {
        if (d.severity != Severity::Blocking) continue;
        if (std::ranges::any_of(in.existing, [&](const ui::PreflightFinding& f) { return f.code == d.code && ui::blocks(f); })) continue;
        ui::PreflightFinding& f = add_finding(add, d.code, d.message, objects_named(in.doc, d.subject));
        f.severity = Severity::Blocking;
        if (f.actors.empty()) nowhere_to_go(f);
    }
}

void produce(const ui::ProducerInput& in, std::vector<ui::PreflightFinding>& add) {
    const std::shared_ptr<const Found>& found = check().shown;
    const ui::EditorController*         c = producer_controller();
    if (!found || c == nullptr || &c->document() != &in.doc) return;
    add_refusals(*found, in, add);
    const auto name_of = [&](ActorId id) {
        const model::Actor* actor = model::find_actor(in.doc, id);
        return actor != nullptr ? ui::shown_object_name(*actor) : std::string("an object");
    };
    // The result can be a moment older than the map, and a home base or trigger that lost its object is said already.
    std::vector<ui::LostLink> links = found->links;
    std::erase_if(links, [&](const ui::LostLink& link) {
        return model::find_actor(in.doc, link.user) == nullptr
            || std::ranges::any_of(in.by_actor.of(link.user), [&](u32 i) { return in.existing[i].code == "VAL.REF.ACTOR"; });
    });
    constexpr std::size_t kNamed = 5;   // deleted objects with a line of their own
    std::size_t           objects = 0;
    for (auto at = links.begin(); at != links.end();) {
        const auto               end = std::ranges::find_if(at, links.end(), [&](const ui::LostLink& l) { return l.gone != at->gone; });
        const std::span<const ui::LostLink> same = ++objects > kNamed ? std::span(at, links.end()) : std::span(at, end);
        std::vector<ActorId>     users;
        for (const ui::LostLink& link : same) users.push_back(link.user);
        std::ranges::sort(users);
        const auto repeats = std::ranges::unique(users);
        users.erase(repeats.begin(), repeats.end());
        if (objects > kNamed) {
            const std::string count = std::to_string(users.size()) + (users.size() == 1 ? " more object" : " more objects");
            add_finding(add, "MAP.LINK.LOST", count + " used something that was deleted and may not work in the game.", std::move(users));
            break;
        }
        add_finding(add, "MAP.LINK.LOST", lost_link_text(same, gone_name(*found, at->gone, c->session().names()), name_of), std::move(users));
        at = end;
    }
    for (const ui::Misplaced& m : found->misplaced) {
        if (model::find_actor(in.doc, m.actor) == nullptr) continue;
        add_finding(add, "MAP.PLACE.WRONG", misplaced_text(m, name_of(m.actor), name_of(m.other)), {m.actor});
    }
}

const ui::FindingProducerRegistration kProducer{"map-mistakes", produce, tick};

}  // namespace

bool map_mistakes_known(const ui::EditorController& c) {
    const Check& state = check();
    return state.document == c.document_generation() && state.work.last() != nullptr;
}

void finish_map_mistakes(const ui::EditorController& c) {
    if (map_mistakes_known(c) || !c.session().is_open()) return;
    Check& state = check();
    forget_other_map(state, c.document_generation());
    auto input = state.copy.next_input(c, c.edit_revision());
    while (!input) input = state.copy.next_input(c, c.edit_revision());
    const auto exported = ui::export_check_input(c.session(), input->document);
    state.work.put(stamp_of(c, c.session().graphs().get()), look_over(*input, exported, c.template_gap(), ui::template_unread(c.session()), graphs_on_objects(c)));
}

std::vector<ui::LostLink> links_to_objects(const ui::EditorController& c, std::span<const ActorId> objects) {
    std::unordered_set<u64> nodeids;
    for (const ActorId id : objects) {
        if (const model::Actor* actor = model::find_actor(c.document(), id)) nodeids.insert(static_cast<u64>(actor->nodeid));
    }
    return ui::links_to(c.document(), nodeids, graphs_on_objects(c));
}

std::string lost_link_text(std::span<const ui::LostLink> links, const std::string& gone, const std::function<std::string(ActorId)>& name_of) {
    if (links.empty()) return {};
    const std::string user = name_of(links.front().user);
    if (links.size() > 1) {
        const std::size_t more = links.size() - 1;
        return user + " and " + std::to_string(more) + (more == 1 ? " other object" : " other objects") + " used " + gone
             + ", which was deleted. They may not work in the game.";
    }
    switch (links.front().use) {
        case ui::LinkUse::Script:
            if (gone == kUnknownObject) return "The script on " + user + " uses an object that isn't in the map, so that part of it does nothing.";
            return user + " used " + gone + ", which was deleted, so that part of its script does nothing now.";
        case ui::LinkUse::List: return user + " has a list of objects it works with, and " + gone + " on it was deleted.";
        case ui::LinkUse::Button: return user + " is the button for " + gone + ", which was deleted, so pressing it may do nothing.";
        case ui::LinkUse::Screen: return user + " is a screen that used " + gone + ", which was deleted, so part of it may stay empty.";
        case ui::LinkUse::MovesWith: return user + " moved with " + gone + ", which was deleted, so it stays where it is now.";
        case ui::LinkUse::Other: break;
    }
    return user + " needs " + gone + ", which was deleted, so it may not work in the game.";
}

}  // namespace echo::shell
