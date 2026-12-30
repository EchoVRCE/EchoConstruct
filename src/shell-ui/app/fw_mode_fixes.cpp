// FW-FIXES (FW design 3.9): the narrow one-click fixes for a missing or broken mode object. Each is offered beside the
// finding's Restore from kit as its second fix (NarrowFixRegistration), only where it can fix, and each is one undo
// step. The Problems buttons and the agent's validate.fix {fix} reach the same handler through apply_fix.
#include <algorithm>
#include <echo/persistence/minted_name.hpp>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/kit_insert.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>
#include <ui/payload_track.hpp>
#include <ui/session.hpp>
#include <ui/object_names.hpp>

namespace echo::ui::fw_fixes {

// fixes-double-add (fw_fixes_tests): the cart-path fix takes any track for a short one, so a second click draws
// another end. The goal and disc fixes cannot double-add: kit_insert holds both by gameplay identity under any fill.
bool g_mutant_any_track_short = false;
// fixes-end-no-event (fw_fixes_tests): Close the track ends the track without the stock end's completion event.
bool g_mutant_end_without_event = false;
// fixes-end-event-unfixed (fw_fixes_tests): VAL.COMBAT.TRACK_END_NO_EVENT is offered only Restore, which can't fix it.
bool g_mutant_end_event_unfixed = false;
// fixes-no-symbol-own-event (fw_fixes_tests): plan_mend takes the stock ~0 for the point's own Reached event, as before
// a5100683d, so a stock track whose end was deleted is never offered Close the track.
bool g_mutant_no_symbol_own_event = false;

namespace {

std::vector<Diagnostic> blocking(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}

Status refused(std::string code, std::string message) { return Status(blocking(std::move(code), std::move(message))); }

template <class T>
Status failed(const Result<T>& r) {
    return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

struct Role {
    std::string_view role;        // the kit member's `root:<role>`
    std::string_view title;       // the undo step: "Add " + title
    std::string_view what;        // the refusal's noun
    std::span<const std::string_view> types;   // the component types that make an object one of them
};
constexpr std::string_view kGoalTypes[] = {registry::kFlagBaseType};
constexpr std::string_view kDiscTypes[] = {registry::kFrisbeeType, registry::kFlagType};
constexpr Role kGoalRole{"goal", "the missing goal", "goal", kGoalTypes};
constexpr Role kDiscRole{"disc", "the disc", "disc", kDiscTypes};

bool fills_role(const kits::Member& m, std::string_view role) {
    const std::optional<kits::Role> r = kits::root_role(m.why);
    return r && kits::role_token(*r) == role;
}

// Read per call, like every other read_kits caller; nullopt when the finding names no kit that reads.
std::optional<kits::Kit> finding_kit(std::string_view key) {
    if (key.empty()) return std::nullopt;
    for (const Result<kits::Kit>& k : kits::read_kits(EditorController::kits_directory())) {
        if (k.has_value() && k.value().key == key) return k.value();
    }
    return std::nullopt;
}

bool has_type(const model::Actor& a, std::span<const std::string_view> types) {
    return std::ranges::any_of(a.components, [types](const model::ComponentInstance& c) {
        return std::ranges::any_of(types, [&c](std::string_view t) { return c.system == codecs::system_of_type(t); });
    });
}

// Combat never takes a goal: only an arena kit's members are offered.
bool kit_offers(const model::Document&, const PreflightFinding& f, const Role& role) {
    const std::optional<kits::Kit> kit = finding_kit(f.kit);
    if (!kit || kit->mode != kits::KitMode::Arena) return false;
    return std::ranges::any_of(kit->members, [&role](const kits::Member& m) { return fills_role(m, role.role); });
}
bool goals_apply(const model::Document& doc, const PreflightFinding& f) { return kit_offers(doc, f, kGoalRole); }
bool disc_applies(const model::Document& doc, const PreflightFinding& f) { return kit_offers(doc, f, kDiscRole); }

// The finding's kit cut down to the members of one role: no scripts, mode, parent or other kits come along.
kits::Kit role_kit(const kits::Kit& whole, const Role& role) {
    kits::Kit k;
    k.key = whole.key;
    k.title = std::string(role.title);
    k.source = whole.source;
    k.mode = whole.mode;
    k.anchor = whole.anchor;
    k.drops = whole.drops;
    std::unordered_set<u64> kept;
    for (const kits::Member& m : whole.members) {
        if (!fills_role(m, role.role)) continue;
        k.members.push_back(m);
        kept.insert(m.nodeid);
    }
    for (const auto& alias : whole.aliases) {
        if (kept.contains(alias.second)) k.aliases.push_back(alias);
    }
    for (u64 owner : whole.scene_rows) {
        if (kept.contains(owner)) k.scene_rows.push_back(owner);
    }
    return k;
}

Status add_role(EditorController& c, const PreflightFinding& f, const Role& role) {
    const std::optional<kits::Kit> whole = finding_kit(f.kit);
    if (!whole || whole->mode != kits::KitMode::Arena) {
        return refused("FIX.KIT.UNREAD", "The " + std::string(role.what) + " comes from an arena kit, and this problem names none the editor can read.");
    }
    const kits::Kit narrow = role_kit(*whole, role);
    const model::Document& doc = c.document();
    std::unordered_set<u64> member_ids;
    for (const kits::Member& m : narrow.members) member_ids.insert(m.nodeid);
    // The game finds these objects by their stock name; one of the same kind under another name is the user's to
    // keep or delete, so the fix selects it instead of adding a second.
    std::vector<ActorId> renamed;
    for (const model::Actor& a : doc.actors) {
        if (has_type(a, role.types) && !member_ids.contains(static_cast<u64>(a.nodeid))) renamed.push_back(a.id);
    }
    if (!renamed.empty()) {
        c.select(renamed, SelectMode::Replace);
        const model::Actor* first = model::find_actor(doc, renamed.front());
        const std::string who = first != nullptr && !first->name.empty() ? "'" + ui::shown_object_name(*first) + "'" : "The selected object";
        return refused("FIX.KIT.RENAMED", who + " is a " + std::string(role.what) + " under another name, and the game finds the "
                                                + std::string(role.what) + " by its stock name. Delete it and click again, or use Restore.");
    }
    Result<persist::KitData> data = persist::read_kit_data(EditorController::kits_directory());
    if (!data.has_value()) return failed(data);
    return c.add_kit(narrow, data.value(), narrow.anchor, persist::KitFill::MissingOnly);
}

Status add_goals(EditorController& c, const PreflightFinding& f) { return add_role(c, f, kGoalRole); }
Status add_disc(EditorController& c, const PreflightFinding& f) { return add_role(c, f, kDiscRole); }

constexpr std::string_view kTrackPointType = "CR15TrackPointCRWin10", kTrackMoverType = "CR15NetTrackMoverCRWin10";

// A track field and the name the Inspector shows for it.
struct TrackField {
    std::string_view name;
    std::string_view shown;
};
constexpr TrackField kNext{"nexttrack.nodeid", "Next point"}, kStart{"starttrackpoint.nodeid", "First point"},
                     kFlags{"component_flags", "End of the track"}, kEvent{"completionevent", "Reached event"};

const model::ComponentInstance* component_of(const model::Actor& a, std::string_view type) {
    const CsNameHash system = codecs::system_of_type(type);
    for (const model::ComponentInstance& c : a.components) {
        if (c.system == system) return &c;
    }
    return nullptr;
}

std::optional<FieldId> field_id(CsNameHash system, std::string_view name) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) return std::nullopt;
    for (const registry::FieldSpec& spec : layout->record->fields) {
        if (spec.name == name) return spec.id;
    }
    return std::nullopt;
}

const model::FieldValue* field(const model::ComponentInstance& c, const TrackField& f) {
    const std::optional<FieldId> id = field_id(c.system, f.name);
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

bool stops(u64 link) { return link == 0 || link == kTrackEnd; }

Status set_link(const model::Actor& a, std::string_view type, const TrackField& f, u64 next, std::vector<persist::AuthoredCommand>& out) {
    const model::ComponentInstance* c = component_of(a, type);
    const std::optional<FieldId> fid = c != nullptr ? field_id(c->system, f.name) : std::nullopt;
    const auto held = fid ? std::ranges::find(c->fields, *fid, &std::pair<FieldId, model::FieldValue>::first) : decltype(c->fields.end()){};
    if (!fid || held == c->fields.end()) return refused("FIX.TRACK.FIELD", "The track object has no " + std::string(f.shown) + " to set.");
    model::FieldValue value = held->second;
    if (std::holds_alternative<Symbol64>(value.v)) value.v = static_cast<Symbol64>(next);
    else if (std::holds_alternative<u32>(value.v)) value.v = static_cast<u32>(next);
    else value.v = next;
    Result<persist::AuthoredCommand> cmd =
        persist::author_set_field(a.id, a.nodeid, c->system, c->instance_name, *fid, std::move(value), held->second, "Edit track");
    if (!cmd.has_value()) return failed(cmd);
    out.push_back(std::move(cmd.value()));
    return Status{};
}

// Where the track stops: the cart (its first point) or a track point (its next one), and what it names now.
struct Stop {
    const model::Actor* actor{};
    bool                cart{};
    u64                 link{};
    u32                 flags{};   // a point's component_flags
    u64                 event{};   // a point's completion event
};
std::optional<Stop> stop_of(const model::Document& doc, const PreflightFinding& f) {
    if (f.actors.empty()) return std::nullopt;
    const model::Actor* a = model::find_actor(doc, f.actors.front());
    if (a == nullptr) return std::nullopt;
    if (const model::ComponentInstance* mover = component_of(*a, kTrackMoverType)) return Stop{a, true, as_u64(field(*mover, kStart))};
    if (const model::ComponentInstance* point = component_of(*a, kTrackPointType)) {
        return Stop{a, false, as_u64(field(*point, kNext)), static_cast<u32>(as_u64(field(*point, kFlags))), as_u64(field(*point, kEvent))};
    }
    return std::nullopt;
}

// The cart names no first point, or a point that is not the end names no next one.
bool cut_short(const Stop& s) { return stops(s.link) && (s.cart || (s.flags & kTrackFinalFlag) == 0); }

bool names_missing(const model::Document& doc, u64 link) {
    return !stops(link) && model::find_actor_by_nodeid(doc, ActorNameHash{link}) == nullptr;
}

// The track points no cart and no other point names, whose own walk ends cleanly: the rest of a cut track.
std::vector<const model::Actor*> loose_heads(const model::Document& doc, const model::Actor& stop) {
    std::unordered_map<u64, const model::Actor*> points;
    std::unordered_set<u64> named;
    for (const model::Actor& a : doc.actors) {
        if (const model::ComponentInstance* p = component_of(a, kTrackPointType)) {
            points.emplace(static_cast<u64>(a.nodeid), &a);
            named.insert(as_u64(field(*p, kNext)));
        } else if (const model::ComponentInstance* m = component_of(a, kTrackMoverType)) {
            named.insert(as_u64(field(*m, kStart)));
        }
    }
    std::vector<const model::Actor*> heads;
    for (const auto& [nodeid, head] : points) {
        if (named.contains(nodeid)) continue;
        std::unordered_set<u64> walked;
        bool clean = true;
        for (u64 at = nodeid; !stops(at); ) {
            const auto it = points.find(at);
            if (it == points.end() || !walked.insert(at).second || it->second == &stop) {
                clean = false;
                break;
            }
            at = as_u64(field(*component_of(*it->second, kTrackPointType), kNext));
        }
        if (clean) heads.push_back(head);
    }
    return heads;
}

// How a cut or broken track is mended: joined to the one loose piece of it left, or, with `may_end` and no piece
// left, ended at the stop.
struct Mend {
    const model::Actor* head{};   // nullptr: the stop becomes the end
};
Result<Mend> plan_mend(const model::Document& doc, const Stop& stop, bool may_end) {
    const std::vector<const model::Actor*> heads = loose_heads(doc, *stop.actor);
    if (heads.size() > 1) {
        return Result<Mend>(blocking("FIX.TRACK.AMBIGUOUS", "The map holds " + std::to_string(heads.size()) + " loose track pieces, so which "
                                     "one continues this track is the user's call. Set its Next point in Details, or use Restore."));
    }
    if (heads.size() == 1) return Result<Mend>(Mend{heads.front()});
    if (stop.cart) {
        return Result<Mend>(blocking("FIX.TRACK.NO_POINTS", "The map holds no loose track points for the cart to start on. Use Restore to put "
                                     "the stock track back."));
    }
    if (!may_end) {
        return Result<Mend>(blocking("FIX.TRACK.NO_REST", "No loose piece of this track is left to reconnect it to. Use Restore to put the "
                                     "stock track back."));
    }
    // The end must send the stock end's Reached event; one the point already sends is the user's. ~0 is the no-symbol
    // value the game's own track points carry, so it is not one.
    if (stop.event != 0 && (stop.event != ~u64{0} || g_mutant_no_symbol_own_event)) {
        return Result<Mend>(blocking("FIX.TRACK.OWN_EVENT", "This track point sends its own Reached event, and the end of the track must "
                                     "send the stock end's. Set it in Details, or use Restore."));
    }
    return Result<Mend>(Mend{});
}

// The completion event the stock end sends (relink carries it to every new end): the end of the track in the
// finding's kit's level.
Result<u64> stock_end_event(const EditorController& c, const PreflightFinding& f) {
    const std::optional<kits::Kit> kit = finding_kit(f.kit);
    const model::Document* source = kit ? c.donor_level(kit->source) : nullptr;
    if (source != nullptr) {
        if (const Result<PayloadTrack> t = payload_track(*source); t.has_value()) {
            const TrackPoint& end = t.value().points.back();   // payload_track refuses a track without points
            if ((end.flags & kTrackFinalFlag) != 0 && end.completion_event != 0) return Result<u64>(end.completion_event);
        }
    }
    return Result<u64>(blocking("FIX.TRACK.NO_STOCK_END", "The end of the track must send the stock end's Reached event, and the "
                                + (kit ? kit->key : std::string("payload")) + " kit's level does not give one. Set the Reached event in the "
                                "Inspector."));
}

// The one command that mends `stop` as `mend` says; an end gets the end flag and `end_event`.
Result<persist::AuthoredCommand> author_mend(const Stop& stop, const Mend& mend, u64 end_event, std::string label) {
    std::vector<persist::AuthoredCommand> parts;
    Status s;
    if (mend.head != nullptr) {
        s = set_link(*stop.actor, stop.cart ? kTrackMoverType : kTrackPointType, stop.cart ? kStart : kNext, static_cast<u64>(mend.head->nodeid), parts);
    } else {
        s = set_link(*stop.actor, kTrackPointType, kNext, kTrackEnd, parts);
        if (s.ok()) s = set_link(*stop.actor, kTrackPointType, kFlags, stop.flags | kTrackFinalFlag, parts);
        if (s.ok() && !g_mutant_end_without_event) s = set_link(*stop.actor, kTrackPointType, kEvent, end_event, parts);
    }
    if (!s.ok()) return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    return persist::author_compound(std::move(parts), std::move(label));
}

// CloseTrack: the track stops before its end (a point after it was deleted). The end it makes needs the stock end's
// event from the kit's level, which only the click reads; Restore needs that same level.
bool close_applies(const model::Document& doc, const PreflightFinding& f) {
    const std::optional<Stop> stop = stop_of(doc, f);
    return stop && cut_short(*stop) && plan_mend(doc, *stop, true).has_value();
}
// ReparentObjective: the cart or a point names a track point the map does not hold, and the rest of the track is
// still in the map to name instead. It never ends the track.
bool reparent_applies(const model::Document& doc, const PreflightFinding& f) {
    const std::optional<Stop> stop = stop_of(doc, f);
    return stop && names_missing(doc, stop->link) && plan_mend(doc, *stop, false).has_value();
}

Status mend_track(EditorController& c, const PreflightFinding& f, bool (*still)(const model::Document&, const Stop&), bool may_end,
                  std::string label) {
    const model::Document& doc = c.document();
    const std::optional<Stop> stop = stop_of(doc, f);
    if (!stop) return refused("FIX.TRACK.NOT_TRACK", "This problem names no payload cart or track point to fix.");
    if (!still(doc, *stop)) return refused("FIX.TRACK.ALREADY_JOINED", "This track no longer stops or breaks there, so there is nothing to fix.");
    const Result<Mend> mend = plan_mend(doc, *stop, may_end);
    if (!mend.has_value()) return failed(mend);
    u64 end_event = 0;
    if (mend.value().head == nullptr) {
        const Result<u64> event = stock_end_event(c, f);
        if (!event.has_value()) return failed(event);
        end_event = event.value();
    }
    Result<persist::AuthoredCommand> cmd = author_mend(*stop, mend.value(), end_event, label);
    if (!cmd.has_value()) return failed(cmd);
    return c.submit_command(std::move(cmd.value()), std::move(label));
}
constexpr char kEndNoEventCode[] = "VAL.COMBAT.TRACK_END_NO_EVENT";
constexpr std::string_view kSendEndEvent = "Send the stock Reached event";

// The end of the track sends no completion event, so the cart reaching it doesn't end the match. Restore can't fix
// this (it only adds missing members); the end gets the stock end's event, as Close the track gives a new end.
bool sends_no_event(const Stop& s) { return !s.cart && (s.flags & kTrackFinalFlag) != 0 && s.event == 0; }
bool end_event_applies(const model::Document& doc, const PreflightFinding& f) {
    const std::optional<Stop> stop = stop_of(doc, f);
    return !g_mutant_end_event_unfixed && stop && sends_no_event(*stop);
}
Status send_end_event(EditorController& c, const PreflightFinding& f) {
    const std::optional<Stop> stop = stop_of(c.document(), f);
    if (!stop || stop->cart) return refused("FIX.TRACK.NOT_TRACK", "This problem names no payload track point to fix.");
    if (!sends_no_event(*stop)) {
        return refused("FIX.TRACK.EVENT_SENT", "This track point is no longer an end without a Reached event, so there is nothing to fix.");
    }
    const Result<u64> event = stock_end_event(c, f);
    if (!event.has_value()) return failed(event);
    std::vector<persist::AuthoredCommand> parts;
    if (Status s = set_link(*stop->actor, kTrackPointType, kEvent, event.value(), parts); !s.ok()) return s;
    Result<persist::AuthoredCommand> cmd = persist::author_compound(std::move(parts), std::string(kSendEndEvent));
    if (!cmd.has_value()) return failed(cmd);
    return c.submit_command(std::move(cmd.value()), std::string(kSendEndEvent));
}

Status close_track(EditorController& c, const PreflightFinding& f) {
    return mend_track(c, f, [](const model::Document&, const Stop& s) { return cut_short(s); }, true, "Close the payload track");
}
Status reparent_objective(EditorController& c, const PreflightFinding& f) {
    return mend_track(c, f, [](const model::Document& doc, const Stop& s) { return names_missing(doc, s.link); }, false,
                      "Reconnect the payload track");
}

// AddCartPath: a track of one point gets its end, a copy of that point drawn one cart-to-point step further on
// (TrackDraw's author_draw_track). Two points are a whole path, so a second click finds nothing to add.
std::optional<PayloadTrack> short_track(const model::Document& doc) {
    Result<PayloadTrack> t = payload_track(doc);
    if (!t.has_value() || t.value().points.size() != 1) return std::nullopt;
    return std::move(t.value());
}
bool cart_path_applies(const model::Document& doc, const PreflightFinding&) { return short_track(doc).has_value(); }

// With the cart on the point itself there is no heading to follow, so the end goes this far along +x.
constexpr f32 kStepWithoutHeading = 8.f;
constexpr f32 kMinHeadingLength = 0.5f;   // a shorter cart-to-point offset gives no usable heading

Status add_cart_path(EditorController& c, const PreflightFinding&) {
    const model::Document& doc = c.document();
    std::optional<PayloadTrack> track = short_track(doc);
    if (!track && g_mutant_any_track_short) {
        if (Result<PayloadTrack> any = payload_track(doc); any.has_value() && !any.value().points.empty()) track = std::move(any.value());
    }
    if (!track) return refused("FIX.TRACK.LONG_ENOUGH", "The payload cart's track already has its start and end points.");
    const model::Actor* cart = model::find_actor(doc, track->mover);
    const Vec3 from = track->points.back().position;
    Vec3 step{kStepWithoutHeading, 0.f, 0.f};
    if (cart != nullptr) {
        const Vec3 d{from.x - cart->transform.pos.x, 0.f, from.z - cart->transform.pos.z};
        if (const f32 len = std::sqrt(d.x * d.x + d.z * d.z); len > kMinHeadingLength) step = {d.x, 0.f, d.z};
    }
    const Vec3 end[] = {{from.x + step.x, from.y, from.z + step.z}};
    Result<persist::AuthoredCommand> cmd =
        author_draw_track(doc, track->points.back().id, end, c.session().map_name(), "Add the end of the cart's track");
    if (!cmd.has_value()) return failed(cmd);
    return c.submit_command(std::move(cmd.value()), "Add the end of the cart's track");
}

// Adding a goal, the disc or a track point removes nothing; re-linking a track changes the user's links.
const FixHandlerRegistration kAddGoals{PreflightFix::AddGoals, add_goals, FixSafety::Safe};
const FixHandlerRegistration kAddDisc{PreflightFix::AddDiscSpawn, add_disc, FixSafety::Safe};
const FixHandlerRegistration kAddCartPath{PreflightFix::AddCartPath, add_cart_path, FixSafety::Safe};
const FixHandlerRegistration kCloseTrack{PreflightFix::CloseTrack, close_track};
const FixHandlerRegistration kEndEvent{PreflightFix::SendEndEvent, send_end_event};
const FixHandlerRegistration kReparent{PreflightFix::ReparentObjective, reparent_objective};

// The producing codes (validate.cpp add_mode_rules, add_objective_gaps): each already carries Restore from kit.
const NarrowFixRegistration kGoalMissing{"VAL.GOAL.MISSING", PreflightFix::AddGoals, "Add the missing goal", goals_apply};
const NarrowFixRegistration kGoalRow{"VAL.MODE.ARENA.GOALS", PreflightFix::AddGoals, "Add the missing goal", goals_apply};
const NarrowFixRegistration kDiscMissing{"VAL.DISC.MISSING", PreflightFix::AddDiscSpawn, "Add the disc", disc_applies};
const NarrowFixRegistration kDiscRow{"VAL.MODE.ARENA.DISC", PreflightFix::AddDiscSpawn, "Add the disc", disc_applies};
const NarrowFixRegistration kPathRow{"VAL.MODE.PAYLOAD.PATH", PreflightFix::AddCartPath, "Add the end of the cart's track", cart_path_applies};
const NarrowFixRegistration kTrackCut{"VAL.COMBAT.TRACK_CUT", PreflightFix::CloseTrack, "Close the track", close_applies};
const NarrowFixRegistration kTrackEndNoEvent{kEndNoEventCode, PreflightFix::SendEndEvent, kSendEndEvent, end_event_applies};
const NarrowFixRegistration kTrackMissing{"VAL.COMBAT.TRACK_MISSING", PreflightFix::ReparentObjective, "Reconnect the track", reparent_applies};
const NarrowFixRegistration kTrackBroken{"VAL.COMBAT.TRACK_BROKEN", PreflightFix::ReparentObjective, "Reconnect the track", reparent_applies};

}  // namespace
}  // namespace echo::ui::fw_fixes
