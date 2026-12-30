#include <ui/inspect.hpp>
#include <ui/finding_text.hpp>
#include <ui/payload_track.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace echo::ui {
namespace {

constexpr std::string_view kTrackPointType = "CR15TrackPointCRWin10", kTrackMoverType = "CR15NetTrackMoverCRWin10";
constexpr std::string_view kNext = "nexttrack.nodeid", kStart = "starttrackpoint.nodeid", kFlags = "component_flags",
                           kEvent = "completionevent";

Diagnostic refusal(std::string code, std::string message) { return {Severity::Blocking, std::move(code), std::move(message), {}, {}}; }

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{refusal(std::move(code), std::move(message))});
}

const model::ComponentInstance* component_of(const model::Actor& a, std::string_view type) {
    for (const model::ComponentInstance& c : a.components) {
        const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
        if (e != nullptr && e->type_name == type) return &c;
    }
    return nullptr;
}

std::optional<FieldId> field_id(CsNameHash system, std::string_view name) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) return std::nullopt;
    for (const registry::FieldSpec& f : layout->record->fields)
        if (f.name == name) return f.id;
    return std::nullopt;
}

const model::FieldValue* field(const model::ComponentInstance& c, std::string_view name) {
    const std::optional<FieldId> id = field_id(c.system, name);
    if (!id) return nullptr;
    const auto it = std::ranges::find(c.fields, *id, &std::pair<FieldId, model::FieldValue>::first);
    return it == c.fields.end() ? nullptr : &it->second;
}

u64 as_u64(const model::FieldValue* v) {
    if (v == nullptr) return 0;
    if (const auto* s = std::get_if<Symbol64>(&v->v)) return static_cast<u64>(*s);
    if (const auto* x = std::get_if<u64>(&v->v)) return *x;
    if (const auto* x = std::get_if<u32>(&v->v)) return *x;
    return 0;
}

void put_u64(model::FieldValue& v, u64 x) {
    if (std::holds_alternative<Symbol64>(v.v)) v.v = static_cast<Symbol64>(x);
    else if (std::holds_alternative<u32>(v.v)) v.v = static_cast<u32>(x);
    else v.v = x;
}

// One field of `a`'s component of `type` set to `next`, against `doc`; nothing when it already holds it.
Status set_field(const model::Document& doc, ActorId id, std::string_view type, std::string_view name, u64 next,
                 std::vector<persist::AuthoredCommand>& out) {
    const model::Actor* a = model::find_actor(doc, id);
    const model::ComponentInstance* c = a != nullptr ? component_of(*a, type) : nullptr;
    const std::optional<FieldId> fid = c != nullptr ? field_id(c->system, name) : std::nullopt;
    if (!fid) return Status({refusal("TRACK.FIELD", "The track point has no " + std::string(name) + " to set.")});
    const auto held = std::ranges::find(c->fields, *fid, &std::pair<FieldId, model::FieldValue>::first);
    if (held == c->fields.end()) return Status({refusal("TRACK.FIELD", "The track point has no " + std::string(name) + " to set.")});
    if (as_u64(&held->second) == next) return Status{};
    model::FieldValue value = held->second;
    put_u64(value, next);
    Result<persist::AuthoredCommand> cmd =
        persist::author_set_field(a->id, a->nodeid, c->system, c->instance_name, *fid, std::move(value), held->second, "Edit track");
    if (!cmd.has_value()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    out.push_back(std::move(cmd.value()));
    return Status{};
}

TrackPoint read_point(const model::Actor& a, const model::ComponentInstance& c) {
    return {a.id, static_cast<u64>(a.nodeid), static_cast<u32>(as_u64(field(c, kFlags))), as_u64(field(c, kEvent)), a.transform.pos};
}

// The commands that make `track` run through `order` (nodeids; a subset or permutation of its points plus any
// point already in `doc`): the start, every next link, the end flag on the last position with the end's completion
// event. `plain` points lose their checkpoint flags too (a copy must not repeat its donor's checkpoint).
Status relink(const model::Document& doc, const PayloadTrack& track, const std::vector<ActorId>& order,
              const std::unordered_set<ActorId>& plain, std::vector<persist::AuthoredCommand>& out) {
    std::unordered_map<ActorId, TrackPoint> point_of;
    for (const ActorId id : order) {
        const model::Actor* a = model::find_actor(doc, id);
        const model::ComponentInstance* c = a != nullptr ? component_of(*a, kTrackPointType) : nullptr;
        if (c == nullptr) return Status({refusal("TRACK.POINT", "An object in the new track order is not a track point.")});
        point_of.emplace(id, read_point(*a, *c));
    }
    const TrackPoint& old_end = track.points.back();
    const ActorId new_end = order.back();
    std::unordered_map<ActorId, u64> event;
    for (const auto& [id, p] : point_of) event[id] = p.completion_event;
    if (new_end != old_end.id) {
        event[new_end] = old_end.completion_event;
        if (point_of.contains(old_end.id)) event[old_end.id] = point_of.at(new_end).completion_event;
    }

    if (Status s = set_field(doc, track.mover, kTrackMoverType, kStart, point_of.at(order.front()).nodeid, out); !s.ok()) return s;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const TrackPoint& p = point_of.at(order[i]);
        const bool last = i + 1 == order.size();
        u32 flags = p.flags & ~kTrackFinalFlag;
        if (plain.contains(p.id)) flags &= ~(kTrackCheckpointFlag | kTrackMajorCheckpointFlag);
        if (last) flags |= kTrackFinalFlag;
        const u64 next = last ? kTrackEnd : point_of.at(order[i + 1]).nodeid;
        for (Status s : {set_field(doc, p.id, kTrackPointType, kNext, next, out), set_field(doc, p.id, kTrackPointType, kFlags, flags, out),
                         set_field(doc, p.id, kTrackPointType, kEvent, event.at(p.id), out)})
            if (!s.ok()) return s;
    }
    return Status{};
}

std::vector<ActorId> ids_of(const PayloadTrack& t) {
    std::vector<ActorId> ids;
    for (const TrackPoint& p : t.points) ids.push_back(p.id);
    return ids;
}

std::optional<std::size_t> index_of(const PayloadTrack& t, ActorId id) {
    for (std::size_t i = 0; i < t.points.size(); ++i)
        if (t.points[i].id == id) return i;
    return std::nullopt;
}

Result<persist::AuthoredCommand> compound(std::vector<persist::AuthoredCommand> parts, std::string label) {
    return persist::author_compound(std::move(parts), std::move(label));
}

}  // namespace

bool is_track_point(const model::Actor& a) { return component_of(a, kTrackPointType) != nullptr; }
bool is_track_mover(const model::Actor& a) { return component_of(a, kTrackMoverType) != nullptr; }

Result<PayloadTrack> payload_track(const model::Document& doc, std::optional<ActorId> any) {
    std::unordered_map<u64, const model::Actor*> by_nodeid;
    by_nodeid.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);

    std::vector<const model::Actor*> movers;
    for (const model::Actor& a : doc.actors)
        if (is_track_mover(a)) movers.push_back(&a);
    if (movers.empty()) return refuse<PayloadTrack>("TRACK.NO_CART", "This map has no payload cart, so it has no track.");

    for (const model::Actor* mover : movers) {
        PayloadTrack track;
        track.mover = mover->id;
        std::unordered_map<u64, std::size_t> seen;   // node id -> its 1-based place on the track
        u64 at = as_u64(field(*component_of(*mover, kTrackMoverType), kStart));
        while (at != kTrackEnd && at != 0) {
            const auto found = by_nodeid.find(at);
            const model::ComponentInstance* c = found != by_nodeid.end() ? component_of(*found->second, kTrackPointType) : nullptr;
            const std::string from = track.points.empty() ? "The cart's first track point" : "Track point " + std::to_string(track.points.size()) + "'s next point";
            if (c == nullptr) {
                return refuse<PayloadTrack>("TRACK.BROKEN", from + " is object " + shown_symbol(at, &doc) + ", which is not a track point of this map, so "
                                                            "the track breaks there. Pick a track point for it, or clear it to end the track.");
            }
            if (const auto [earlier, fresh] = seen.try_emplace(at, track.points.size() + 1); !fresh) {
                return refuse<PayloadTrack>("TRACK.LOOP", from + " is point " + std::to_string(earlier->second) + " again, so the track loops "
                                                          "and the cart never reaches an end. Clear that link, or point it at a new track point.");
            }
            track.points.push_back(read_point(*found->second, *c));
            at = as_u64(field(*c, kNext));
        }
        const bool wanted = !any || *any == mover->id || index_of(track, *any).has_value();
        if (!wanted) continue;
        if (track.points.empty()) return refuse<PayloadTrack>("TRACK.EMPTY", "The payload cart's track has no points.");
        // An unmarked last point is still the end the cart reaches; every track edit relinks and marks it.
        return Result<PayloadTrack>(std::move(track));
    }
    return refuse<PayloadTrack>("TRACK.NOT_ON_TRACK", "That object is not on a payload track.");
}

namespace {

// The point new points are copied from: the nearest plain one (no checkpoint or final flag) at or before `at`, else
// the first after it, else the point itself.
ActorId plain_donor(const PayloadTrack& t, std::size_t at) {
    const auto is_plain = [](const TrackPoint& p) { return (p.flags & (kTrackFinalFlag | kTrackCheckpointFlag | kTrackMajorCheckpointFlag)) == 0; };
    for (std::size_t i = at + 1; i-- > 0;)
        if (is_plain(t.points[i])) return t.points[i].id;
    for (std::size_t i = at + 1; i < t.points.size(); ++i)
        if (is_plain(t.points[i])) return t.points[i].id;
    return t.points[at].id;
}

template <typename T, typename U>
Result<T> refused_as(const Result<U>& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

// A scratch copy of the document that the steps of a track edit are authored on and applied to in turn, so each
// step sees the ones before it. Its stack issues the live stack's next ids, so the same steps make the same
// objects in the real document.
struct TrackScratch {
    explicit TrackScratch(const model::Document& live) : doc(live), stack(doc) { stack.continue_ids_from(live); }
    model::Document     doc;
    model::CommandStack stack;
};

// One point inserted after `after`: the copy, the links, the move, appended to `parts` in the order they apply and
// applied to the scratch. Returns the new point.
Result<ActorId> insert_step(TrackScratch& scratch, const model::Document& live, ActorId after, Vec3 world, std::string_view map_name,
                            std::vector<persist::AuthoredCommand>& parts) {
    Result<PayloadTrack> track = payload_track(scratch.doc, after);
    if (!track.has_value()) return refused_as<ActorId>(track);
    const PayloadTrack& t = track.value();
    const std::size_t   at = *index_of(t, after);

    // A copy is named when it is authored, so it is authored on the scratch, which holds the copies before it. A
    // duplicate keeps a pointer to the document it was authored on and reads it when it runs, and the scratch does
    // not outlive the authoring call, so the part handed out is the same journal entry bound to the live document.
    const ActorId                    donors[] = {plain_donor(t, at)};
    Result<persist::AuthoredCommand> copy = persist::author_duplicate(scratch.doc, donors, map_name);
    if (!copy.has_value()) return refused_as<ActorId>(copy);
    Result<persist::AuthoredCommand> on_live = persist::rebind_into(copy.value().entry, live);
    if (!on_live.has_value()) return refused_as<ActorId>(on_live);
    const std::size_t before = scratch.doc.actors.size();
    scratch.stack.apply(std::move(copy.value().command));
    if (scratch.doc.actors.size() != before + 1)
        return refuse<ActorId>("TRACK.COPY", "Copying the track point made " + std::to_string(scratch.doc.actors.size() - before)
                                                 + " objects instead of one.");
    parts.push_back(std::move(on_live.value()));
    const std::size_t   first_edit = parts.size();
    const model::Actor& added = scratch.doc.actors.back();
    const ActorId       added_id = added.id;

    std::vector<ActorId> order = ids_of(t);
    order.insert(order.begin() + static_cast<std::ptrdiff_t>(at + 1), added_id);
    if (Status s = relink(scratch.doc, t, order, {added_id}, parts); !s.ok())
        return Result<ActorId>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    Trs placed = added.transform;
    placed.pos = world;
    Result<persist::AuthoredCommand> move = persist::author_set_transform(added_id, added.nodeid, placed, added.transform);
    if (!move.has_value()) return refused_as<ActorId>(move);
    parts.push_back(std::move(move.value()));
    const inspect::ActorMove follow{added_id, added.transform, placed};
    inspect::add_transform_dependents(scratch.doc, std::span<const inspect::ActorMove>(&follow, 1), parts);

    // The links and the move name their object and hold no document, so a second command from the same entry is
    // the same edit; it runs on the scratch for the next step to read.
    for (std::size_t i = first_edit; i < parts.size() && !g_mutant_track_draw_stale_scratch; ++i) {
        Result<persist::AuthoredCommand> twin = persist::rebind(parts[i].entry);
        if (!twin.has_value()) return refused_as<ActorId>(twin);
        scratch.stack.apply(std::move(twin.value().command));
    }
    return Result<ActorId>(added_id);
}

}  // namespace

Result<persist::AuthoredCommand> author_insert_track_point(const model::Document& doc, ActorId after, Vec3 world, std::string_view map_name) {
    return author_draw_track(doc, after, std::span(&world, 1), map_name, "Add track point");
}

Result<persist::AuthoredCommand> author_draw_track(const model::Document& doc, ActorId after, std::span<const Vec3> world, std::string_view map_name,
                                                   std::string_view label) {
    if (world.empty()) return refuse<persist::AuthoredCommand>("TRACK.NO_POINTS", "No track points were clicked, so there is nothing to add.");
    TrackScratch                          scratch(doc);
    std::vector<persist::AuthoredCommand> parts;
    for (const Vec3& at : world) {
        Result<ActorId> added = insert_step(scratch, doc, after, at, map_name, parts);
        if (!added.has_value()) return refused_as<persist::AuthoredCommand>(added);
        after = added.value();
    }
    return compound(std::move(parts), std::string(label));
}

void TrackDraw::begin(ActorId after) {
    active_ = true;
    after_ = after;
    points_.clear();
}

void TrackDraw::cancel() noexcept {
    active_ = false;
    points_.clear();
}

Status TrackDraw::finish(EditorController& controller, std::string_view map_name) {
    const std::vector<Vec3> points = std::move(points_);
    const ActorId           start = after_;
    cancel();
    if (points.empty()) return Status();
    const auto refused = [](const Result<persist::AuthoredCommand>& r) { return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end())); };
    if (g_mutant_track_draw_many_undos) {
        ActorId after = start;
        for (const Vec3& at : points) {
            Result<persist::AuthoredCommand> insert = author_insert_track_point(controller.document(), after, at, map_name);
            if (!insert.has_value()) return refused(insert);
            if (Status s = controller.submit_command(std::move(insert.value()), "Add track point"); !s.ok()) return s;
            const Result<PayloadTrack> track = payload_track(controller.document(), after);
            after = track.value().points[*index_of(track.value(), after) + 1].id;
        }
        return Status();
    }
    Result<persist::AuthoredCommand> drawn = author_draw_track(controller.document(), start, points, map_name);
    if (!drawn.has_value()) return refused(drawn);
    return controller.submit_command(std::move(drawn.value()), "Draw track");
}

Result<persist::AuthoredCommand> author_delete_track_point(const model::Document& doc, ActorId point) {
    Result<PayloadTrack> track = payload_track(doc, point);
    if (!track.has_value()) return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(track.diagnostics().begin(), track.diagnostics().end()));
    const PayloadTrack& t = track.value();
    if (t.points.size() <= 2)
        return refuse<persist::AuthoredCommand>("TRACK.TOO_SHORT", "A payload track needs at least two points, so this one cannot be deleted.");
    std::vector<ActorId> order = ids_of(t);
    std::erase(order, point);
    // The delete rewrites the track point table as it stands, so the links are authored after it, on a scratch
    // copy where it already ran.
    const ActorId gone[] = {point};
    Result<persist::AuthoredCommand> probe = persist::author_delete(doc, gone);
    Result<persist::AuthoredCommand> removed = persist::author_delete(doc, gone);
    if (!probe.has_value()) return probe;
    if (!removed.has_value()) return removed;
    model::Document scratch = doc;
    {
        model::CommandStack stack(scratch);
        stack.apply(std::move(probe.value().command));
    }
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(removed.value()));
    if (Status s = relink(scratch, t, order, {}, parts); !s.ok())
        return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    return compound(std::move(parts), "Delete track point");
}

Result<persist::AuthoredCommand> author_move_track_point(const model::Document& doc, ActorId point, std::size_t to) {
    Result<PayloadTrack> track = payload_track(doc, point);
    if (!track.has_value()) return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(track.diagnostics().begin(), track.diagnostics().end()));
    const PayloadTrack& t = track.value();
    if (to >= t.points.size())
        return refuse<persist::AuthoredCommand>("TRACK.POSITION", "The track has " + std::to_string(t.points.size()) + " points; position "
                                                                      + std::to_string(to + 1) + " does not exist.");
    std::vector<ActorId> order = ids_of(t);
    std::erase(order, point);
    order.insert(order.begin() + static_cast<std::ptrdiff_t>(to), point);
    std::vector<persist::AuthoredCommand> parts;
    if (Status s = relink(doc, t, order, {}, parts); !s.ok())
        return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    if (parts.empty()) return refuse<persist::AuthoredCommand>("TRACK.UNCHANGED", "The point is already at that position.");
    return compound(std::move(parts), "Reorder track");
}

namespace {

const model::ComponentInstance* forward_spawn_script(const model::Actor& a) {
    for (const model::ComponentInstance& c : a.components) {
        const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
        if (e != nullptr && e->type_name == "CScriptCRWin10" && as_u64(field(c, "scriptasset")) == kForwardSpawnScript) return &c;
    }
    return nullptr;
}

// The orb script's actordata names for its four landing spots, read off both stock Fission orbs (rows 0-3).
constexpr u64 kLandingParams[] = {0x89ae1be6963c233full, 0x89ae1be5963c233full, 0x89ae1be4963c233full, 0x89ae1be3963c233full};

}  // namespace

bool is_forward_spawn(const model::Actor& a) { return forward_spawn_script(a) != nullptr; }

std::vector<ForwardSpawn> forward_spawns(const model::Document& doc) {
    std::vector<ForwardSpawn> out;
    struct Named {
        std::size_t spawn;
        u64         param, name;
    };
    std::vector<Named>                           rows;
    std::unordered_map<u64, const model::Actor*> named;   // only the few the orbs name: the view asks every frame
    for (const model::Actor& a : doc.actors) {
        const model::ComponentInstance* script = forward_spawn_script(a);
        if (script == nullptr) continue;
        ForwardSpawn spawn{a.id, static_cast<u64>(a.nodeid), a.transform.pos, {}, {}};
        const Result<model::NestedFieldRef> params = model::NestedAccess::resolve(script->system, "actordata", "name");
        const Result<model::NestedFieldRef> actors = model::NestedAccess::resolve(script->system, "actordata", "actor_name");
        if (params.has_value() && actors.has_value()) {
            const std::vector<const model::FieldValue*> param = model::NestedAccess::read(*script, params.value());
            const std::vector<const model::FieldValue*> actor = model::NestedAccess::read(*script, actors.value());
            for (std::size_t row = 0; row < actor.size(); ++row) {
                const u64 name = as_u64(actor[row]);
                if (name == 0) continue;
                rows.push_back({out.size(), row < param.size() ? as_u64(param[row]) : 0, name});
                named.emplace(name, nullptr);
            }
        }
        out.push_back(std::move(spawn));
    }
    if (rows.empty()) return out;
    for (const model::Actor& a : doc.actors) {
        const auto at = named.find(static_cast<u64>(a.nodeid));
        if (at != named.end() && at->second == nullptr) at->second = &a;
    }
    for (const Named& row : rows) {
        const model::Actor* actor = named.at(row.name);
        if (actor == nullptr) out[row.spawn].missing.push_back(row.name);
        else if (std::ranges::find(kLandingParams, row.param) != std::end(kLandingParams))
            out[row.spawn].landings.push_back({actor->id, row.name, actor->transform.pos});
    }
    return out;
}

}  // namespace echo::ui
