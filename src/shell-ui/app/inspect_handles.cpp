// Viewport handles (WEEK_PLAN_1016 B4a): hit testing, drags, staging and commit. Drawing is recorded as world-space
// lines and dots that the viewport projects (gizmo_overlay.cpp).
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/handle_math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <variant>

#include <echo/codecs/zone_frames.hpp>
#include <ui/controller.hpp>

namespace echo::ui::inspect {
namespace {

constexpr f32 kGrabPixels = 7.f;
constexpr f32 kPoseRingPixels = 42.f;
constexpr int kRingSegments = 48;
constexpr int kLeastRingSegments = 12;
constexpr u32 kIdleRgba = 0x4FC3F7FFu;
constexpr u32 kHoverRgba = 0xFFD54FFFu;
constexpr u32 kDragRgba = 0xFFFFFFFFu;

struct Key {
    const void* owner = nullptr;
    u32         id = 0;
    u8          part = 0;
    bool operator==(const Key&) const = default;
};

struct Drag {
    Key      key;
    bool     started = false;
    bool     staged = false;
    bool     touched = true;
    BoxHit   grab;
    Ray      press;
    BoxValue start;   // box; pose (zero half); point and sphere use centre, sphere radius in half.x
};

struct CardHost {
    ActorId                          actor{};
    int                              component = -1;
    std::unique_ptr<EditContextHost> host;
    bool                             seen = false;
};

struct Runtime {
    HandleFrame             frame;
    std::optional<Key>      hover, next_hover;
    bool                    hover_locked = false, next_hover_locked = false;
    // Whose handles are being offered now (set per card, per overlay handle) and whose the hovered one is.
    ActorId                 offer_actor{}, next_hover_actor{};
    bool                    offer_selected = true, next_hover_selected = false;
    f32                     next_distance = 0.f;
    std::optional<Drag>     drag;
    std::optional<Key>      focus;
    std::vector<HandleLine> lines;
    std::vector<HandleDot>  dots;
    std::vector<HandleText> texts;
    std::vector<CardHost>   cards;
    std::vector<std::unique_ptr<OverlayHandleContextHost>> overlays;
};

Runtime& rt() {
    static Runtime runtime;
    return runtime;
}

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 mul(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
f32  length(Vec3 a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }

f32 grab_radius(const Vec3& at) {
    const HandleFrame& f = rt().frame;
    return kGrabPixels * f.metres_per_pixel * std::max(length(sub(at, f.eye)), 0.01f);
}

void offer_hover(const Key& key, f32 distance, bool locked = false) {
    Runtime& r = rt();
    if (r.drag || (r.frame.only_handle && key.id != r.frame.only_handle)) return;
    // A locked handle wins only when no draggable one is under the cursor.
    if (!r.next_hover || (locked == r.next_hover_locked ? distance < r.next_distance : !locked)) {
        r.next_hover = key;
        r.next_hover_locked = locked;
        r.next_distance = distance;
        r.next_hover_actor = r.offer_actor;
        r.next_hover_selected = r.offer_selected;
    }
}

// An overlay handle belongs to the selection when the object it edits, or the one it links to, is selected.
void offer_as_overlay(std::span<const ActorId> selection, const HandleStyle& style) {
    const auto selected = [&](ActorId id) { return id != ActorId{} && std::ranges::find(selection, id) != selection.end(); };
    Runtime& r = rt();
    r.offer_actor = style.owner != ActorId{} ? style.owner : style.link_to;
    r.offer_selected = selected(style.owner) || selected(style.link_to);
}

HandleState idle_state(const Key& key) { return rt().hover == key ? HandleState::Hover : HandleState::Idle; }

// The drag `key` owns, started on its first frame; nullptr when it owns none.
Drag* drag_of(const Key& key) {
    Runtime& r = rt();
    if (!r.drag || !(r.drag->key == key)) return nullptr;
    r.drag->touched = true;
    return &*r.drag;
}

u32 colour_of(const HandleStyle& style, HandleState state) {
    if (state == HandleState::Dragging) return kDragRgba;
    if (state == HandleState::Hover) return kHoverRgba;
    return style.colour_rgba != 0 ? style.colour_rgba : kIdleRgba;
}

HandleState stronger(HandleState a, HandleState b) {
    constexpr std::array<int, 5> rank = {0, 1, 2, 4, 3};   // Idle, Hover, Dragging, Released, Cancelled
    return rank[static_cast<int>(a)] >= rank[static_cast<int>(b)] ? a : b;
}

// Whether any of the box's handles can be in the picture. The rings reach furthest out.
bool in_view(const Obb& box) {
    const HandleFrame& f = rt().frame;
    if (f.view_angle <= 0.f) return true;
    const f32  grab = grab_radius(box.pos);
    const f32  reach = box_ring_radius(box_handle_extent(box, grab)) + grab;
    const Vec3 to = sub(box.pos, f.eye);
    const f32  distance = length(to);
    if (distance <= reach) return true;
    const f32 along = (to.x * f.forward.x + to.y * f.forward.y + to.z * f.forward.z) / distance;
    return std::acos(std::clamp(along, -1.f, 1.f)) <= f.view_angle + std::asin(reach / distance);
}

// A ring a few pixels wide looks the same with fewer lines.
int ring_segments(const Vec3& centre, f32 radius) {
    const f32 pixels = radius * kGrabPixels / std::max(grab_radius(centre), 1e-6f);
    return static_cast<int>(std::clamp(pixels, static_cast<f32>(kLeastRingSegments), static_cast<f32>(kRingSegments)));
}

BoxHit hit_box_handles(const Ray& ray, const Obb& box) {
    if (!in_view(box)) return {};
    const Obb shown = box_handle_extent(box, grab_radius(box.pos));
    return hit_box(ray, shown, grab_radius(box.pos), box_ring_radius(shown));
}

void draw_ring(const Vec3& centre, const Quat& rot, u8 axis, f32 radius, u32 colour) {
    const RingPlane plane = ring_plane_around(axis);
    const int       segments = ring_segments(centre, radius);
    Vec3            prev = ring_point(centre, rot, radius, plane, 0, segments);
    for (int i = 1; i <= segments; ++i) {
        const Vec3 next = ring_point(centre, rot, radius, plane, i, segments);
        rt().lines.push_back({prev, next, colour, false});
        prev = next;
    }
}

void draw_link(const model::Document& doc, const Vec3& from, const HandleStyle& style) {
    if (style.link_to == ActorId{}) return;
    for (const model::Actor& actor : doc.actors) {
        if (actor.id == style.link_to) rt().lines.push_back({from, actor.transform.pos, colour_of(style, HandleState::Idle), true});
    }
}

void draw_box(const Obb& box, const HandleStyle& style, HandleState state) {
    if (!in_view(box)) return;
    const u32 colour = colour_of(style, state);
    std::array<Vec3, 8> corner;
    for (int i = 0; i < 8; ++i) {
        const Vec3 local{(i & 1) ? box.half.x : -box.half.x, (i & 2) ? box.half.y : -box.half.y, (i & 4) ? box.half.z : -box.half.z};
        corner[static_cast<std::size_t>(i)] = add(box.pos, rotate(box.rot, local));
    }
    for (int i = 0; i < 8; ++i) {
        for (const int bit : {1, 2, 4}) {
            if ((i & bit) == 0) rt().lines.push_back({corner[static_cast<std::size_t>(i)], corner[static_cast<std::size_t>(i | bit)], colour, style.dashed});
        }
    }
    rt().dots.push_back({box.pos, colour, 6.f});
    const Obb shown = box_handle_extent(box, grab_radius(box.pos));
    const f32 ring = box_ring_radius(shown);
    for (u8 axis = 0; axis < 3; ++axis) {
        const Vec3 dir = rotate(box.rot, {axis == 0 ? 1.f : 0.f, axis == 1 ? 1.f : 0.f, axis == 2 ? 1.f : 0.f});
        const f32  half = axis == 0 ? shown.half.x : axis == 1 ? shown.half.y : shown.half.z;
        rt().dots.push_back({add(box.pos, mul(dir, half)), colour, 5.f});
        rt().dots.push_back({add(box.pos, mul(dir, -half)), colour, 5.f});
        draw_ring(box.pos, box.rot, axis, ring, (colour & 0xFFFFFF00u) | 0x70u);
    }
}

// The phase a drag is in after this frame's input; cancels on Esc and on a document change under staged values.
enum class Step : u8 { Drag, Release, Cancel };
Step step_of(const Drag& d, const EditContext* edit) {
    const HandleFrame& f = rt().frame;
    if (f.escape || (edit != nullptr && d.staged && !edit->dragging())) return Step::Cancel;
    return f.down ? Step::Drag : Step::Release;
}

// A free-form point, or one part of a sphere/line, written into `world` while dragged.
HandleState free_point(const void* owner, u32 id, u8 part, Vec3& world, const HandleStyle& style) {
    Runtime&    r = rt();
    const Key   key{owner, id, part};
    HandleState state = idle_state(key);
    if (Drag* d = drag_of(key)) {
        if (!d->started) {
            d->started = true;
            d->press = r.frame.ray;
            d->start.centre = world;
        }
        const Step step = step_of(*d, nullptr);
        world = step == Step::Cancel ? d->start.centre : drag_point(d->start.centre, d->press, r.frame.ray, r.frame.grid);
        state = step == Step::Cancel ? HandleState::Cancelled : step == Step::Release ? HandleState::Released : HandleState::Dragging;
        if (step != Step::Drag) r.drag.reset();
    } else {
        f32 along = 0.f;
        if (ray_point_distance(r.frame.ray, world, &along) <= grab_radius(world) && along > 0.f) offer_hover(key, along, style.locked);
    }
    r.dots.push_back({world, colour_of(style, state), 6.f});
    return state;
}

HandleState free_pose(const void* owner, u32 id, Vec3& world, Quat& ori, const HandleStyle& style) {
    Runtime&    r = rt();
    const Key   key{owner, id, 0};
    const Trs   identity{};
    const f32   ring = kPoseRingPixels / kGrabPixels * grab_radius(world);
    HandleState state = idle_state(key);
    if (Drag* d = drag_of(key)) {
        if (!d->started) {
            d->started = true;
            d->press = r.frame.ray;
            d->start = {world, ori, {}};
            d->grab = hit_box(r.frame.ray, {world, ori, {}}, grab_radius(world), ring);
            if (d->grab.part == BoxPart::None) d->grab.part = BoxPart::Centre;
        }
        const Step step = step_of(*d, nullptr);
        const BoxValue next = step == Step::Cancel ? d->start
                                                   : drag_box(d->start, identity, d->grab, d->press, r.frame.ray, r.frame.grid, r.frame.angle_deg);
        world = next.centre;
        ori = next.rot;
        state = step == Step::Cancel ? HandleState::Cancelled : step == Step::Release ? HandleState::Released : HandleState::Dragging;
        if (step != Step::Drag) r.drag.reset();
    } else if (const BoxHit hit = hit_box(r.frame.ray, {world, ori, {}}, grab_radius(world), ring); hit.part != BoxPart::None) {
        offer_hover(key, hit.distance);
    }
    const u32 colour = colour_of(style, state);
    r.dots.push_back({world, colour, 6.f});
    for (u8 axis = 0; axis < 3; ++axis) draw_ring(world, ori, axis, ring, colour);
    return state;
}

HandleState free_line(const void* owner, u32 id, Vec3& a, Vec3& b, const HandleStyle& style) {
    const HandleState sa = free_point(owner, id, 0, a, style);
    const HandleState sb = free_point(owner, id, 1, b, style);
    const HandleState state = stronger(sa, sb);
    rt().lines.push_back({a, b, colour_of(style, state), style.dashed});
    return state;
}

HandleState free_box(const void* owner, u32 id, Obb& world, const HandleStyle& style) {
    Runtime&    r = rt();
    const Key   key{owner, id, 0};
    const Trs   identity{};
    HandleState state = idle_state(key);
    if (Drag* d = drag_of(key)) {
        if (!d->started) {
            d->started = true;
            d->press = r.frame.ray;
            d->start = {world.pos, world.rot, world.half};
            d->grab = hit_box_handles(r.frame.ray, world);
            if (d->grab.part == BoxPart::None) {
                r.drag.reset();
                return HandleState::Idle;
            }
        }
        const Step     step = step_of(*d, nullptr);
        const BoxValue next = step == Step::Cancel ? d->start
                                                   : drag_box(d->start, identity, d->grab, d->press, r.frame.ray, r.frame.grid, r.frame.angle_deg);
        world = Obb{next.centre, next.rot, next.half};
        state = step == Step::Cancel ? HandleState::Cancelled : step == Step::Release ? HandleState::Released : HandleState::Dragging;
        if (step != Step::Drag) r.drag.reset();
    } else if (const BoxHit hit = hit_box_handles(r.frame.ray, world); hit.part != BoxPart::None) {
        offer_hover(key, hit.distance, style.locked);
    }
    draw_box(world, style, state);
    return state;
}

std::optional<Trs> frame_of(const model::Document& doc, ActorId frame) {
    if (frame == ActorId{}) return Trs{};
    for (const model::Actor& actor : doc.actors) {
        if (actor.id == frame) return actor.transform;
    }
    return std::nullopt;
}

template <class T>
const T* leaf_of(const EditContext& edit, RowRef row, std::string_view leaf) {
    const model::FieldValue* value = edit.value(row, leaf);
    return value != nullptr ? std::get_if<T>(&value->v) : nullptr;
}

template <class T>
void stage_leaf(EditContext& edit, Drag& d, RowRef row, std::string_view leaf, const T& next) {
    model::FieldValue value = *edit.value(row, leaf);
    value.v = next;
    edit.stage(row, leaf, std::move(value));
    d.staged = true;
}

bool same(const Vec3& a, const Vec3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
bool same(const Quat& a, const Quat& b) { return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w; }

// Where a stored box stands in the world, and the frame its handles drag it in: the object's own, or for a trigger zone
// the one its export carries it with (codecs/zone_frames.hpp).
class BoxPlace {
public:
    explicit BoxPlace(const EditContext& edit) : now_(edit.actor().transform) {
        const model::Actor& actor = edit.actor();
        if (codecs::is_zone_system(edit.component().system))
            zone_ = codecs::zone_view_reference(edit.controller().import_pose(static_cast<u64>(actor.nodeid)), actor, edit.component());
    }
    Obb world(const BoxValue& stored) const {
        return zone_ ? codecs::zone_box_world(*zone_, now_, {stored.centre, stored.rot, stored.half}) : box_world(stored, now_);
    }
    BoxValue dragged(const BoxValue& start, const BoxHit& grab, const Ray& press, const Ray& ray, f32 grid, f32 angle_deg) const {
        if (!zone_) return drag_box(start, now_, grab, press, ray, grid, angle_deg);
        const Obb      own = codecs::zone_box_on_object(*zone_, {start.centre, start.rot, start.half});
        const BoxValue from{own.pos, own.rot, own.half};
        const BoxValue to = drag_box(from, codecs::zone_drag_frame(*zone_, now_), grab, press, ray, grid, angle_deg);
        const Obb      stored = codecs::zone_box_from_object(*zone_, {to.centre, to.rot, to.half});
        // What the drag left alone keeps its bits.
        return {same(to.centre, from.centre) ? start.centre : stored.pos, same(to.rot, from.rot) ? start.rot : stored.rot, to.half};
    }

private:
    Trs                now_;
    std::optional<Trs> zone_;
};

const char* commit_label(BoxPart part) {
    return part == BoxPart::Face ? "Resize box" : part == BoxPart::Ring ? "Rotate box" : "Move box";
}

}  // namespace

const model::Document&          HandleContext::document() const { return edit_->document(); }
const model::Actor&             HandleContext::actor() const { return edit_->actor(); }
const model::ComponentInstance& HandleContext::component() const { return edit_->component(); }
EditContext&                    HandleContext::edit() { return *edit_; }
bool                            HandleContext::show_all() const { return show_all_; }

HandleState HandleContext::box(u32 id, const BoxBinding& binding, HandleStyle style) {
    const Vec3* centre = leaf_of<Vec3>(*edit_, binding.row, binding.centre);
    const Quat* rot = leaf_of<Quat>(*edit_, binding.row, binding.orientation);
    const Vec3* half = leaf_of<Vec3>(*edit_, binding.row, binding.half_size);
    if (centre == nullptr || rot == nullptr || half == nullptr) return HandleState::Idle;
    Runtime&    r = rt();
    const Key   key{edit_, id, 0};
    const BoxPlace place(*edit_);
    BoxValue    shown{*centre, *rot, *half};
    HandleState state = idle_state(key);
    if (Drag* d = drag_of(key)) {
        if (!d->started) {
            d->started = true;
            d->press = r.frame.ray;
            d->start = shown;
            const Obb world = place.world(shown);
            d->grab = hit_box_handles(r.frame.ray, world);
            if (d->grab.part == BoxPart::None) {
                r.drag.reset();
                return HandleState::Idle;
            }
        }
        const Step step = step_of(*d, edit_);
        if (step == Step::Cancel) {
            edit_->cancel();
            shown = d->start;
            state = HandleState::Cancelled;
        } else {
            const BoxValue next = place.dragged(d->start, d->grab, d->press, r.frame.ray, r.frame.grid, r.frame.angle_deg);
            if (!same(next.centre, shown.centre)) stage_leaf(*edit_, *d, binding.row, binding.centre, next.centre);
            if (!same(next.rot, shown.rot)) stage_leaf(*edit_, *d, binding.row, binding.orientation, next.rot);
            if (!same(next.half, shown.half)) stage_leaf(*edit_, *d, binding.row, binding.half_size, next.half);
            shown = next;
            state = HandleState::Dragging;
            if (step == Step::Release) {
                if (edit_->dragging()) edit_->commit(commit_label(d->grab.part));
                state = HandleState::Released;
            }
        }
        if (step != Step::Drag) r.drag.reset();
    } else {
        const Obb world = place.world(shown);
        if (const BoxHit hit = hit_box_handles(r.frame.ray, world); hit.part != BoxPart::None) {
            offer_hover(key, hit.distance);
        }
    }
    const Obb world = place.world(shown);
    draw_box(world, style, state);
    draw_link(document(), world.pos, style);
    return state;
}

HandleState HandleContext::point(u32 id, RowRef row, std::string_view leaf, ActorId frame_actor, HandleStyle style) {
    const Vec3*              stored = leaf_of<Vec3>(*edit_, row, leaf);
    const std::optional<Trs> frame = frame_of(document(), frame_actor);
    if (stored == nullptr || !frame) return HandleState::Idle;
    Runtime&    r = rt();
    const Key   key{edit_, id, 0};
    Vec3        world = local_to_world(*frame, *stored);
    HandleState state = idle_state(key);
    if (Drag* d = drag_of(key)) {
        if (!d->started) {
            d->started = true;
            d->press = r.frame.ray;
            d->start.centre = world;
        }
        const Step step = step_of(*d, edit_);
        if (step == Step::Cancel) {
            edit_->cancel();
            world = d->start.centre;
            state = HandleState::Cancelled;
        } else {
            world = drag_point(d->start.centre, d->press, r.frame.ray, r.frame.grid);
            const Vec3 local = world_to_local(*frame, world);
            if (!same(local, *stored)) stage_leaf(*edit_, *d, row, leaf, local);
            state = HandleState::Dragging;
            if (step == Step::Release) {
                if (edit_->dragging()) edit_->commit("Move point");
                state = HandleState::Released;
            }
        }
        if (step != Step::Drag) r.drag.reset();
    } else {
        f32 along = 0.f;
        if (ray_point_distance(r.frame.ray, world, &along) <= grab_radius(world) && along > 0.f) offer_hover(key, along);
    }
    r.dots.push_back({world, colour_of(style, state), 6.f});
    draw_link(document(), world, style);
    return state;
}

HandleState HandleContext::point(u32 id, Vec3& world, HandleStyle style) { return free_point(edit_, id, 0, world, style); }
HandleState HandleContext::pose(u32 id, Vec3& world, Quat& ori, HandleStyle style) { return free_pose(edit_, id, world, ori, style); }
HandleState HandleContext::line(u32 id, Vec3& a, Vec3& b, HandleStyle style) { return free_line(edit_, id, a, b, style); }

HandleState HandleContext::box(u32 id, Obb& world, HandleStyle style) { return free_box(edit_, id, world, style); }

HandleState HandleContext::sphere(u32 id, Vec3& centre, f32& radius, HandleStyle style) {
    const HandleState moved = free_point(edit_, id, 0, centre, style);
    Vec3              knob = add(centre, {radius, 0.f, 0.f});
    const HandleState sized = free_point(edit_, id, 1, knob, style);
    if (sized == HandleState::Dragging || sized == HandleState::Released) {
        radius = std::max(0.f, snap(length(sub(knob, centre)), rt().frame.grid));
    } else if (sized == HandleState::Cancelled) {
        radius = length(sub(knob, centre));
    }
    const HandleState state = stronger(moved, sized);
    const u32         colour = colour_of(style, state);
    for (u8 axis = 0; axis < 3; ++axis) draw_ring(centre, {}, axis, radius, colour);
    return state;
}

std::optional<u32> HandleContext::active_handle() const {
    const Runtime& r = rt();
    if (r.drag && r.drag->key.owner == edit_) return r.drag->key.id;
    if (r.hover && r.hover->owner == edit_) return r.hover->id;
    return std::nullopt;
}

HandleAction HandleContext::action(u32 id) {
    const Runtime& r = rt();
    if (!r.focus || r.focus->owner != edit_ || r.focus->id != id) return HandleAction::None;
    if (r.frame.delete_pressed) return HandleAction::Delete;
    if (r.frame.duplicate_pressed) return HandleAction::Duplicate;
    return HandleAction::None;
}

const model::Document&   OverlayHandleContext::document() const { return state_->controller.document(); }
std::span<const ActorId> OverlayHandleContext::selection() const { return state_->targets; }

HandleState OverlayHandleContext::point(u32 id, Vec3& world, HandleStyle style) {
    offer_as_overlay(selection(), style);
    return free_point(this, id, 0, world, style);
}
HandleState OverlayHandleContext::pose(u32 id, Vec3& world, Quat& ori, HandleStyle style) {
    offer_as_overlay(selection(), style);
    return free_pose(this, id, world, ori, style);
}
HandleState OverlayHandleContext::line(u32 id, Vec3& a, Vec3& b, HandleStyle style) {
    offer_as_overlay(selection(), style);
    return free_line(this, id, a, b, style);
}

HandleState OverlayHandleContext::box(u32 id, Obb& world, HandleStyle style) {
    offer_as_overlay(selection(), style);
    return free_box(this, id, world, style);
}

HandleAction OverlayHandleContext::action(u32 id) {
    const Runtime& r = rt();
    if (!r.focus || r.focus->owner != this || r.focus->id != id) return HandleAction::None;
    if (r.frame.delete_pressed) return HandleAction::Delete;
    if (r.frame.duplicate_pressed) return HandleAction::Duplicate;
    return HandleAction::None;
}

u64 OverlayHandleContext::document_generation() const { return state_->controller.document_generation(); }
u64 OverlayHandleContext::content_revision() const { return state_->controller.content_revision(); }

Status OverlayHandleContext::submit(persist::AuthoredCommand command, std::string_view label) {
    return state_->controller.submit_command(std::move(command), std::string(label));
}

bool handle_hovered() { return rt().next_hover.has_value() && !rt().next_hover_locked; }
bool handle_active() { return rt().drag.has_value(); }
bool unselected_handle_hovered() { return handle_hovered() && !rt().next_hover_selected; }

namespace {
bool g_key_guard = true;
}
bool handles_own_edit_keys() { return g_key_guard && (handle_hovered() || handle_active()); }
void set_handle_key_guard(bool on) { g_key_guard = on; }

void begin_handle_frame(const HandleFrame& frame) {
    Runtime& r = rt();
    // A drag whose handle was not drawn last frame (card closed, actor deselected) ends without a commit.
    if (r.drag && !r.drag->touched) r.drag.reset();
    if (r.drag) r.drag->touched = false;
    r.frame = frame;
    r.hover = r.next_hover;
    r.hover_locked = r.next_hover && r.next_hover_locked;
    r.next_hover.reset();
    r.lines.clear();
    r.dots.clear();
    r.texts.clear();
    if (frame.pressed && r.hover && !r.hover_locked && !r.drag) {
        r.drag = Drag{*r.hover};
        r.drag->touched = false;
        r.focus = r.hover;
    }
}

void run_handles(EditorController& controller, bool show_all) {
    Runtime& r = rt();
    for (CardHost& card : r.cards) card.seen = false;
    const Selection& selection = controller.selection();
    r.offer_actor = {};
    r.offer_selected = true;
    for (const model::Actor& actor : controller.document().actors) {
        const bool selected = selection.contains(actor.id);
        if (!selected && !show_all) continue;
        for (std::size_t ci = 0; ci < actor.components.size(); ++ci) {
            const ComponentEditor* editor = editor_for(actor.components[ci].system);
            if (editor == nullptr || editor->handles == nullptr || (!selected && !editor->handles_when_unselected)) continue;
            const int index = static_cast<int>(ci);
            auto card = std::find_if(r.cards.begin(), r.cards.end(),
                                     [&](const CardHost& c) { return c.actor == actor.id && c.component == index; });
            if (card == r.cards.end()) {
                const ActorId id = actor.id;
                r.cards.push_back({id, index, std::make_unique<EditContextHost>(controller, std::span(&id, 1), index)});
                card = std::prev(r.cards.end());
            }
            card->seen = true;
            if (!card->host->sync()) continue;
            HandleContextHost context(*card->host, !selected);
            r.offer_actor = actor.id;
            r.offer_selected = selected;
            editor->handles(context);
        }
    }
    std::erase_if(r.cards, [&](const CardHost& c) {
        if (c.seen) return false;
        if (r.drag && r.drag->key.owner == static_cast<const EditContext*>(c.host.get())) r.drag.reset();
        return true;
    });

    const std::span<const HandleOverlay> overlays = handle_overlays();
    r.overlays.resize(overlays.size());
    for (std::size_t i = 0; i < overlays.size(); ++i) {
        if (overlays[i].enabled == nullptr || !overlays[i].enabled() || overlays[i].handles == nullptr) continue;
        auto& host = r.overlays[i];
        const bool dragging = host && r.drag && r.drag->key.owner == static_cast<const OverlayHandleContext*>(host.get());
        if (!host || (!dragging && !std::ranges::equal(host->selection(), selection.actors()))) {
            if (host && r.drag && r.drag->key.owner == static_cast<const OverlayHandleContext*>(host.get())) r.drag.reset();
            host = std::make_unique<OverlayHandleContextHost>(controller, selection.actors());
        }
        overlays[i].handles(*host);
    }
}

void reset_handles() {
    Runtime& r = rt();
    r.drag.reset();
    r.hover.reset();
    r.next_hover.reset();
    r.focus.reset();
    r.cards.clear();
    r.overlays.clear();
    r.lines.clear();
    r.dots.clear();
    r.texts.clear();
}

void add_handle_lines(std::span<const HandleLine> lines) { rt().lines.insert(rt().lines.end(), lines.begin(), lines.end()); }
void add_handle_text(const HandleText& text) { rt().texts.push_back(text); }

std::span<const HandleLine> handle_lines() { return rt().lines; }
std::span<const HandleDot>  handle_dots() { return rt().dots; }
std::span<const HandleText> handle_texts() { return rt().texts; }

}  // namespace echo::ui::inspect
