// Row or grid, Mirror and Scatter: the settings are in Details, the copies show see-through in the map until they are made.
#include <algorithm>
#include <array>
#include <cmath>
#include <random>

#include <echo/document-model/scene_lights.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <lucide_icons.h>
#include <ui/kit_catalog.hpp>
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>

#include "agent/row_source.hpp"
#include "agent/spatial_math.hpp"
#include "arrange_menu.hpp"
#include "kit_imgui.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "viewport_tool_hooks.hpp"

namespace echo::shell {
namespace {

using agent::operator+;
using agent::operator-;

constexpr std::size_t kMostEach = 500;       // what a field takes
constexpr std::size_t kManyCopies = 500;     // more get a warning
constexpr std::size_t kMostCopies = 5'000;

enum class Job : u8 { None, Row, Mirror, Scatter };

struct Choices {
    agent::RowChoice     row;
    agent::MirrorChoice  mirror;
    agent::ScatterChoice scatter;
};

struct Drag {
    std::size_t        place{};
    std::array<u32, 3> nth{};   // which copy along x, y and z
    Vec3               grabbed{}, normal{}, step{};
};

struct Tool {
    Job                            job{Job::None};
    std::vector<agent::CopySource> sources;
    Aabb                           box;
    MirrorPlane                    team;
    std::vector<agent::CopyPlace>  places;    // what the map shows
    std::vector<agent::CopyPlace>  settled;   // found by a trial run: dropped to the floor, or scattered
    bool                           is_settled{};
    std::string                    refusal;
    std::vector<ActorId>           actors;    // the selection this job is for
    std::vector<LightId>           lights;
    std::size_t                    undo_depth{};
    std::optional<Drag>            drag;
    bool                           focus_first{};
};
Tool    g_tool;
Choices g_kept;   // stays for the next time
Choices g_live;   // g_kept with the value being dragged

Vec3 size_of(const Aabb& b) { return b.hi - b.lo; }
f32& axis_of(Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

bool same_selection(const Shell& s) {
    const ui::Selection& picked = s.controller.selection();
    return std::ranges::equal(picked.actors(), g_tool.actors) && std::ranges::equal(picked.lights(), g_tool.lights);
}

void read_sources(Shell& s) {
    g_tool.sources = copy_sources(s);
    if (g_tool.job == Job::Scatter) std::erase_if(g_tool.sources, [](const agent::CopySource& source) { return source.light; });   // it looks for a floor under each
    g_tool.box = agent::copy_bounds(g_tool.sources);
    if (g_tool.job == Job::Mirror) g_tool.team = team_mirror_plane(s);
    g_tool.undo_depth = s.session().commands().undo_depth();
    g_tool.is_settled = false;
}

// ---- Where the copies go

Vec3 mirror_centre() {
    switch (g_live.mirror.pivot) {
        case agent::MirrorPivot::LevelCentre:     return g_tool.team.centre;
        case agent::MirrorPivot::SelectionCentre: return {(g_tool.box.lo.x + g_tool.box.hi.x) * 0.5f, g_tool.box.lo.y, (g_tool.box.lo.z + g_tool.box.hi.z) * 0.5f};
        case agent::MirrorPivot::WorldOrigin:     break;
    }
    return {};
}

std::size_t copies_asked() {
    const agent::RowChoice& row = g_live.row;
    switch (g_tool.job) {
        case Job::Row:     return (std::size_t{row.count[0]} * row.count[1] * row.count[2] - 1) * g_tool.sources.size();
        case Job::Scatter: return std::size_t{g_live.scatter.count} * g_tool.sources.size();
        case Job::Mirror:  return (g_live.mirror.kind == agent::MirrorKind::TurnedCopies ? g_live.mirror.copies - 1 : 1) * g_tool.sources.size();
        case Job::None:    break;
    }
    return 0;
}

bool needs_trial() { return g_tool.job == Job::Scatter || (g_tool.job == Job::Row && g_live.row.drop_to_floor); }

std::optional<Vec3> place_in(const mcp::Json& at) {
    const auto& v = at.items();
    if (v.size() != 3) return std::nullopt;
    return Vec3{static_cast<f32>(v[0].as_number()), static_cast<f32>(v[1].as_number()), static_cast<f32>(v[2].as_number())};
}

void settle_row(Shell& s, std::vector<agent::CopyPlace> places) {
    const std::string batch = agent::landing_batch(g_tool.sources, places);
    if (!batch.empty()) {   // lights alone stay where they are
        const std::optional<mcp::Json> reply = arrange_reply(s, batch, true, g_tool.refusal);
        if (!reply) return;
        const auto& ops = (*reply)["ops"].items();
        std::size_t op = 0;
        for (agent::CopyPlace& place : places) {
            const agent::CopySource& source = g_tool.sources[place.source];
            if (source.light || op >= ops.size()) continue;
            const auto& landed = ops[op++]["value"].items();
            if (const std::optional<Vec3> at = landed.empty() ? std::nullopt : place_in(landed.front())) place.move = *at - source.pos;
        }
    }
    g_tool.settled = std::move(places);
}

// The trial finds room for each copy; how each is turned and sized is decided here, so the preview shows it.
void settle_scatter(Shell& s) {
    const agent::ScatterChoice& choice = g_live.scatter;
    agent::ArrangeTargets       targets;
    for (const agent::CopySource& source : g_tool.sources) targets.push_back({source.handle, source.bounds});
    agent::ScatterChoice places_only = choice;
    places_only.random_size = false;
    if (choice.random_size) {   // room for the biggest
        const Vec3 size = size_of(g_tool.box);
        places_only.spacing = std::max(choice.spacing, std::hypot(size.x, size.z) * std::max(choice.size_lo, choice.size_hi));
    }
    const std::optional<mcp::Json> reply = arrange_reply(s, agent::scatter_batch(targets, places_only), true, g_tool.refusal);
    if (!reply) return;
    std::mt19937 random(choice.seed);
    const f32    smallest = std::min(choice.size_lo, choice.size_hi), widest = std::abs(choice.size_hi - choice.size_lo);
    const auto&  ops = (*reply)["ops"].items();
    for (std::size_t i = 0; i < ops.size() && i < g_tool.sources.size(); ++i) {
        for (const mcp::Json& landed : ops[i]["value"].items()) {
            const f32                 turn = static_cast<f32>(random() % 360u);
            const f32                 size = smallest + widest * static_cast<f32>(random() % 1001u) / 1000.f;
            const std::optional<Vec3> at = place_in(landed);
            if (!at) continue;
            const agent::CopySource& source = g_tool.sources[i];
            agent::CopyPlace         place{.source = i, .move = *at - source.pos, .turn = choice.random_turn ? turn : 0.f, .size = choice.random_size ? size : 1.f};
            place.move.y += (source.pos.y - source.bounds.lo.y) * (place.size - 1.f);   // it grows about its origin; the underside stays on the floor
            g_tool.settled.push_back(place);
        }
    }
    if (g_tool.settled.empty()) g_tool.refusal = "There is no free floor for them here. Try a bigger area, or less space between them.";
}

void place_copies(Shell& s) {
    if (copies_asked() > kMostCopies) {
        g_tool.places.clear();
        g_tool.is_settled = false;
        return;
    }
    if (g_tool.job == Job::Row) g_tool.places = agent::row_places(g_tool.sources.size(), size_of(g_tool.box), g_live.row);
    if (g_tool.job == Job::Mirror)
        g_tool.places = agent::mirror_places(g_tool.sources, g_live.mirror, mirror_centre(), agent::mirror_normal(g_live.mirror.kind, g_tool.team.normal));
    if (!needs_trial()) {
        g_tool.refusal.clear();
        return;
    }
    // A trial run costs as much as making the copies, so not while a value is being dragged.
    if (!g_tool.is_settled && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        g_tool.settled.clear();
        if (g_tool.job == Job::Row) settle_row(s, g_tool.places);
        else settle_scatter(s);
        g_tool.is_settled = true;
    }
    if (g_tool.is_settled && (g_tool.refusal.empty() || g_tool.job == Job::Scatter)) g_tool.places = g_tool.settled;
}

// ---- The settings

// After a field: `change` writes what it says. A dragged value counts only once it is let go.
template <class Change>
void take(bool final, Change&& change) {
    const bool preview = field_state() == FieldState::Preview;
    if (!final && !preview) return;
    change(g_live);
    if (final) change(g_kept);
    g_tool.is_settled = false;
}

std::array<std::optional<double>, 3> three(double x, double y, double z) { return {x, y, z}; }
u32 whole(double v, u32 least, u32 most) { return static_cast<u32>(std::clamp(std::round(v), static_cast<double>(least), static_cast<double>(most))); }

void draw_row() {
    const agent::RowChoice row = g_kept.row;
    int                    axis = 0;
    NumberEdit             edit;
    if (std::exchange(g_tool.focus_first, false)) ImGui::SetKeyboardFocusHere();
    bool final = xyz_field(kit::label("How many"), three(row.count[0], row.count[1], row.count[2]), NumberSpec{.min = 1, .max = kMostEach + 1, .decimals = 0}, axis, edit);
    take(final, [&](Choices& c) {
        u32& count = c.row.count[static_cast<std::size_t>(axis)];
        count = whole(edit.on(row.count[static_cast<std::size_t>(axis)]), 1, kMostEach + 1);
    });
    item_tooltip("row.count");
    final = xyz_field(kit::label("Gap"), three(row.gap.x, row.gap.y, row.gap.z), NumberSpec{.min = -1000, .max = 1000, .unit = "m"}, axis, edit);
    take(final, [&](Choices& c) {
        Vec3 gap = row.gap;
        axis_of(gap, axis) = static_cast<f32>(edit.on(axis_of(gap, axis)));
        c.row.gap = gap;
    });
    item_tooltip("row.gap");
    static constexpr ui::UserText kBetween[] = {"Between edges", "Between middles"};
    int                           between = 0;
    if (choice_field(kit::label("Measured"), kBetween, row.between_edges ? 0 : 1, between)) take(true, [&](Choices& c) {
        // The copies stay where they are; only the numbers change.
        Vec3       size = size_of(g_tool.box);
        const bool edges = between == 0;
        for (int i = 0; i < 3; ++i) {
            f32& gap = axis_of(c.row.gap, i);
            if (edges != c.row.between_edges) gap = agent::row_gap(agent::row_step(gap, axis_of(size, i), c.row.between_edges), axis_of(size, i), edges);
        }
        c.row.between_edges = edges;
    });
    final = number_field(kit::label("Turn each by"), row.turn, NumberSpec{.min = -360, .max = 360, .unit = "\xC2\xB0", .decimals = 0}, edit);
    take(final, [&](Choices& c) { c.row.turn = static_cast<f32>(edit.on(row.turn)); });
    bool drop = false;
    if (switch_field(kit::label("Drop to the floor"), row.drop_to_floor, drop)) take(true, [&](Choices& c) { c.row.drop_to_floor = drop; });
}

void draw_mirror() {
    const agent::MirrorChoice     mirror = g_kept.mirror;
    static constexpr ui::UserText kKinds[] = {"Turned to the other side", "Mirror image", "Flipped left to right", "Flipped front to back", "Copies in a ring"};
    static constexpr ui::UserText kPivots[] = {"The map", "What you picked", "The map's zero point"};
    int                           now = 0;
    if (choice_field(kit::label("How"), kKinds, static_cast<int>(mirror.kind), now)) take(true, [&](Choices& c) { c.mirror.kind = static_cast<agent::MirrorKind>(now); });
    item_tooltip("mirror.how");
    if (choice_field(kit::label("Across the middle of"), kPivots, static_cast<int>(mirror.pivot), now))
        take(true, [&](Choices& c) { c.mirror.pivot = static_cast<agent::MirrorPivot>(now); });
    if (mirror.kind == agent::MirrorKind::TurnedCopies) {
        NumberEdit edit;
        const bool final = number_field(kit::label("Pieces in the ring"), mirror.copies, NumberSpec{.min = 2, .max = 36, .decimals = 0}, edit);
        take(final, [&](Choices& c) { c.mirror.copies = whole(edit.on(mirror.copies), 2, 36); });
        return;
    }
    bool swap = false;
    if (switch_field(kit::label("Swap teams"), mirror.swap_team, swap)) take(true, [&](Choices& c) { c.mirror.swap_team = swap; });
    item_tooltip("mirror.swap_teams");
}

void draw_scatter() {
    const agent::ScatterChoice scatter = g_kept.scatter;
    NumberEdit                 edit;
    if (std::exchange(g_tool.focus_first, false)) ImGui::SetKeyboardFocusHere();
    bool final = number_field(kit::label(g_tool.sources.size() > 1 ? "How many of each" : "How many"), scatter.count, NumberSpec{.min = 1, .max = kMostEach, .decimals = 0}, edit);
    take(final, [&](Choices& c) { c.scatter.count = whole(edit.on(scatter.count), 1, kMostEach); });
    const auto metres = [&](const ui::UserLabel& label, f32 agent::ScatterChoice::* value, double least, double most) {
        const bool done = number_field(label, scatter.*value, NumberSpec{.min = least, .max = most, .unit = "m"}, edit);
        take(done, [&](Choices& c) { c.scatter.*value = static_cast<f32>(edit.on(scatter.*value)); });
    };
    metres(kit::label("Within"), &agent::ScatterChoice::radius, 0.5, 200);
    item_tooltip("scatter.within");
    metres(kit::label("Space between"), &agent::ScatterChoice::spacing, 0, 50);
    bool now = false;
    if (switch_field(kit::label("Turn at random"), scatter.random_turn, now)) take(true, [&](Choices& c) { c.scatter.random_turn = now; });
    if (switch_field(kit::label("Size at random"), scatter.random_size, now)) take(true, [&](Choices& c) { c.scatter.random_size = now; });
    if (scatter.random_size) {
        const auto times = [&](const ui::UserLabel& label, f32 agent::ScatterChoice::* value) {
            const bool done = number_field(label, scatter.*value, NumberSpec{.min = 0.1, .max = 5, .unit = "x"}, edit);
            take(done, [&](Choices& c) { c.scatter.*value = static_cast<f32>(edit.on(scatter.*value)); });
        };
        times(kit::label("Smallest"), &agent::ScatterChoice::size_lo);
        times(kit::label("Biggest"), &agent::ScatterChoice::size_hi);
    }
    if (kit::Button(ICON_LC_DICES "  Another layout", kit::Kind::Secondary, kit::Size::Sm)) take(true, [](Choices& c) { ++c.scatter.seed; });
}

void draw_tool(Shell& s) {
    if (g_tool.job == Job::None) return;
    if (!s.session().is_open() || !same_selection(s)) return leave_details(s);   // another command took over
    if (s.session().commands().undo_depth() != g_tool.undo_depth) read_sources(s);
    if (g_tool.sources.empty()) return leave_details(s);
    if (!g_tool.drag) g_live = g_kept;
    switch (g_tool.job) {
        case Job::Row:     draw_row(); break;
        case Job::Mirror:  draw_mirror(); break;
        case Job::Scatter: draw_scatter(); break;
        case Job::None:    return;
    }
    place_copies(s);
    const std::size_t asked = copies_asked();
    std::string       note = g_tool.refusal;
    if (asked > kMostCopies) note = "At most " + std::to_string(kMostCopies) + " copies at once. This would make " + std::to_string(asked) + ".";
    else if (note.empty() && g_tool.is_settled && g_tool.job == Job::Scatter && g_tool.places.size() < asked)
        note = "Only " + std::to_string(g_tool.places.size()) + " of " + std::to_string(asked) + " fit here.";
    else if (note.empty() && asked > kManyCopies) note = "That's " + std::to_string(asked) + " copies. Making them takes a moment, and so many can slow the game down.";
    if (note.empty()) return;
    ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
    kit::TextWrapped(ui::shown_text(note));
    ImGui::PopStyleColor();
}

// ---- Making them

std::string make_label(Shell&) {
    if (g_tool.places.empty() || !g_tool.refusal.empty() || (needs_trial() && !g_tool.is_settled)) return {};
    return g_tool.places.size() == 1 ? "Make 1 copy" : "Make " + std::to_string(g_tool.places.size()) + " copies";
}

struct Things {
    std::vector<ActorId> actors;
    std::vector<LightId> lights;
};

struct Copies {
    Things      originals, copies;   // beside each other, parts included
    Things      picked;              // the copies without the parts and lights that came along
    std::string note;
};

void append(Things& to, std::span<const ActorId> actors, std::span<const LightId> lights) {
    to.actors.insert(to.actors.end(), actors.begin(), actors.end());
    to.lights.insert(to.lights.end(), lights.begin(), lights.end());
}

// Row and Scatter: the first copy of every source is one set, the second another, so links between them follow.
std::optional<Copies> copy_to_places(Shell& s, const char* label) {
    using Set = ui::EditorController::CopySet;
    const model::Document&   doc = s.controller.document();
    std::vector<Set>         sets;
    std::vector<std::size_t> nth(g_tool.sources.size());
    for (const agent::CopyPlace& place : g_tool.places) {
        const agent::CopySource& source = g_tool.sources[place.source];
        const std::size_t        round = nth[place.source]++;
        if (sets.size() <= round) sets.resize(round + 1);
        const auto placed = [&](Trs at) {
            at.pos = source.pos + place.move;
            at.rot = agent::quat_mul(agent::quat_from_yaw_deg(place.turn), at.rot);
            at.scale = agent::operator*(at.scale, place.size);
            return at;
        };
        if (source.light) {
            const std::optional<LightId> id = agent::light_of_handle(source.handle);
            const auto                   light = id ? std::ranges::find(doc.lights, *id, &model::SceneLight::id) : doc.lights.end();
            if (light == doc.lights.end()) continue;
            const Result<Trs> pose = model::light_world_pose(doc, *light);
            if (!pose.has_value()) continue;
            sets[round].lights.push_back(*id);
            sets[round].light_places.push_back(placed(pose.value()));
            continue;
        }
        const std::vector<ActorId> id = agent::actors_of_handles(doc, std::span(&source.handle, 1));
        if (id.empty()) continue;
        sets[round].objects.push_back(id.front());
        sets[round].object_places.push_back(placed(model::find_actor(doc, id.front())->transform));
    }
    const auto made = s.controller.copy_objects(sets, label);
    if (!made.has_value()) {
        message(s, made.diagnostics().empty() ? "The copies could not be made." : made.diagnostics().front().message);
        return std::nullopt;
    }
    for (const Diagnostic& d : made.diagnostics()) log(s, log_level(d), d.message);

    // file_copies tells a second copy of a folder from a bigger one by the originals being named once; they are named
    // again only when some found no room and the rounds are uneven.
    const bool even = std::ranges::all_of(sets, [&](const Set& set) { return set.objects == sets.front().objects && set.lights == sets.front().lights; });
    Copies     out{.note = ui::copy_note(made.diagnostics())};
    for (std::size_t i = 0; i < sets.size(); ++i) {
        const ui::EditorController::ObjectCopies& set = made.value()[i];
        if (i == 0 || !even) append(out.originals, set.originals, set.light_originals);
        append(out.copies, set.actors, set.lights);
        for (std::size_t n = 0; n < set.actors.size(); ++n)
            if (std::ranges::find(sets[i].objects, set.originals[n]) != sets[i].objects.end()) out.picked.actors.push_back(set.actors[n]);
        for (std::size_t n = 0; n < set.lights.size(); ++n)
            if (std::ranges::find(sets[i].lights, set.light_originals[n]) != sets[i].lights.end()) out.picked.lights.push_back(set.lights[n]);
    }
    return out;
}

// The mirror op turns models that have no mirror image and swaps teams; it copies through the same function.
std::optional<Copies> copy_mirrored(Shell& s) {
    const agent::CopyBatch         batch = agent::mirror_copies_batch(g_tool.sources, g_tool.places, g_live.mirror, mirror_centre());
    std::string                    refusal;
    const std::optional<mcp::Json> reply = arrange_reply(s, batch.json, false, refusal);
    if (!reply) {
        message(s, refusal);
        return std::nullopt;
    }
    Copies                                      out;
    const std::vector<std::vector<std::string>> made = agent::copies_made(*reply, batch, g_tool.sources);
    std::size_t                                 rounds = 0;
    for (const auto& of_one : made) rounds = std::max(rounds, of_one.size());
    const model::Document& doc = s.controller.document();
    const auto             with_parts = [&](const std::string& handle) {
        const auto ids = persist::duplicated_actors(doc, agent::actors_of_handles(doc, std::span(&handle, 1)));
        return ids.has_value() ? ids.value() : std::vector<ActorId>();
    };
    for (std::size_t round = 0; round < rounds; ++round) {
        for (std::size_t i = 0; i < made.size(); ++i) {
            if (round >= made[i].size()) continue;
            if (g_tool.sources[i].light) {
                const std::optional<LightId> from = agent::light_of_handle(g_tool.sources[i].handle), copy = agent::light_of_handle(made[i][round]);
                if (!from || !copy) continue;
                if (round == 0) out.originals.lights.push_back(*from);
                out.copies.lights.push_back(*copy);
                out.picked.lights.push_back(*copy);
                continue;
            }
            const std::vector<ActorId> from = with_parts(g_tool.sources[i].handle), to = with_parts(made[i][round]);
            const std::vector<LightId> from_lights = s.controller.lights_with(from, {}), to_lights = s.controller.lights_with(to, {});
            for (const ActorId id : agent::actors_of_handles(doc, std::span(&made[i][round], 1))) out.picked.actors.push_back(id);
            if (from.size() != to.size() || from_lights.size() != to_lights.size()) continue;   // a mirrored model of its own, not a copy
            if (round == 0) append(out.originals, from, from_lights);
            append(out.copies, to, to_lights);
        }
    }
    for (const std::string& notice : agent::arrange_notices(*reply)) {
        log(s, LogLevel::Info, notice);
        if (notice.find("W_CHIRAL_FALLBACK") != std::string::npos) out.note += (out.note.empty() ? "" : " ") + std::string("Some models have no mirror image, so those copies are turned round instead.");
        if (notice.starts_with("UI.COPY.")) out.note += (out.note.empty() ? "" : " ") + notice.substr(notice.find(": ") + 2);
    }
    return out;
}

void make_copies(Shell& s) {
    if (g_tool.job == Job::None || g_tool.places.empty() || (needs_trial() && !g_tool.is_settled)) return;
    if (s.controller.edit_locked()) return message(s, "The assistant is changing the map. Try again when it has finished.");
    const Job             job = g_tool.job;
    std::optional<Copies> made = job == Job::Mirror ? copy_mirrored(s) : copy_to_places(s, job == Job::Row ? "Row or grid" : "Scatter");
    g_tool.job = Job::None;
    if (!made) return;
    file_copies(s, ObjectIds{made->originals.actors, made->originals.lights}, ObjectIds{made->copies.actors, made->copies.lights});
    const std::size_t count = made->picked.actors.size() + made->picked.lights.size();
    if (job == Job::Row) append(made->picked, g_tool.actors, g_tool.lights);   // the original is one of the row
    s.controller.select_box(made->picked.actors, made->picked.lights, ui::SelectMode::Replace);
    message(s, (count == 1 ? "Made 1 copy." : "Made " + std::to_string(count) + " copies.") + (made->note.empty() ? "" : " " + made->note));
}

void stop(Shell&) { g_tool = {}; }

std::string banner(Shell&) {
    return g_tool.job == Job::Row ? "Drag a see-through copy to change the gap. Enter makes them, Esc stops." : "Enter makes the see-through copies, Esc stops.";
}

void open_tool(Shell& s, Job job, const char* title) {
    leave_details(s);
    g_tool = {.job = job, .focus_first = job != Job::Mirror};
    const ui::Selection& picked = s.controller.selection();
    g_tool.actors.assign(picked.actors().begin(), picked.actors().end());
    g_tool.lights.assign(picked.lights().begin(), picked.lights().end());
    read_sources(s);
    if (g_tool.sources.empty()) {
        g_tool = {};
        return message(s, job == Job::Scatter ? "Click an object in the map first. Lights can't be scattered." : "Click an object in the map first.");
    }
    g_live = g_kept;
    take_details(s, {.title = title, .banner = banner, .draw = draw_tool, .apply_label = make_label, .apply = make_copies, .cancel = stop});
}

// ---- In the map

std::optional<ImVec2> on_screen(const Shell& s, ImVec2 origin, Vec3 world) {
    const auto pixel = ui::project_to_pixel(s.viewport.camera, world, s.viewport.texture_width, s.viewport.texture_height);
    return pixel ? std::optional(ImVec2(origin.x + (*pixel)[0], origin.y + (*pixel)[1])) : std::nullopt;
}

struct Ghost {
    std::array<ImVec2, 8> corners;   // bit 0: x, bit 1: y, bit 2: z of the box's high side
    ImVec2                lo{FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX};
};

std::optional<Ghost> ghost_of(const Shell& s, ImVec2 origin, const agent::CopyPlace& place) {
    const agent::CopySource& source = g_tool.sources[place.source];
    const Aabb&              b = source.bounds;
    Ghost                    out;
    for (std::size_t i = 0; i < out.corners.size(); ++i) {
        const Vec3                  corner{(i & 1) != 0 ? b.hi.x : b.lo.x, (i & 2) != 0 ? b.hi.y : b.lo.y, (i & 4) != 0 ? b.hi.z : b.lo.z};
        const std::optional<ImVec2> at = on_screen(s, origin, agent::copied_point(place, source, corner));
        if (!at) return std::nullopt;   // behind the camera
        out.corners[i] = *at;
        out.lo = ImVec2(std::min(out.lo.x, at->x), std::min(out.lo.y, at->y));
        out.hi = ImVec2(std::max(out.hi.x, at->x), std::max(out.hi.y, at->y));
    }
    return out;
}

void draw_ghost(ImDrawList* draw, const Ghost& ghost, bool lit) {
    static constexpr int kFaces[6][4] = {{0, 2, 6, 4}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 1, 3, 2}, {4, 5, 7, 6}};
    const ImU32          rgb = tok::accent & ~IM_COL32_A_MASK;
    const ImU32          fill = rgb | (lit ? 60u : 28u) << IM_COL32_A_SHIFT, edge = rgb | (lit ? 255u : 170u) << IM_COL32_A_SHIFT;
    for (const auto& f : kFaces) draw->AddQuadFilled(ghost.corners[f[0]], ghost.corners[f[1]], ghost.corners[f[2]], ghost.corners[f[3]], fill);
    for (std::size_t i = 0; i < ghost.corners.size(); ++i)
        for (const std::size_t bit : {1u, 2u, 4u})
            if ((i & bit) == 0) draw->AddLine(ghost.corners[i], ghost.corners[i | bit], edge, px(lit ? 2.f : 1.f));
}

std::optional<Vec3> on_plane(const Shell& s, ImVec2 origin, Vec3 through, Vec3 normal) {
    const ViewportView& v = s.viewport;
    const ImVec2        mouse = ImGui::GetIO().MousePos;
    const render::Ray   ray = render::ray_through_pixel(v.camera, mouse.x - origin.x, mouse.y - origin.y, v.texture_width, v.texture_height);
    const f32           along = agent::dot(ray.dir, normal);
    if (std::abs(along) < 1e-4f) return std::nullopt;
    const f32 t = agent::dot(through - ray.origin, normal) / along;
    constexpr f32 kFarthest = 5000.f;   // near the horizon one pixel would throw the copy out of the map
    if (t <= 0.f || t * std::sqrt(agent::dot(ray.dir, ray.dir)) > kFarthest) return std::nullopt;
    return ray.origin + Vec3{ray.dir.x * t, ray.dir.y * t, ray.dir.z * t};
}

void start_drag(const Shell& s, ImVec2 origin, std::size_t place) {
    const agent::RowChoice& row = g_kept.row;
    const u32               nth = static_cast<u32>(place / g_tool.sources.size()) + 1;   // row_places' order: x, then z, then y
    Drag                    drag{.place = place, .nth = {nth % row.count[0], nth / (row.count[0] * row.count[2]), nth / row.count[0] % row.count[2]}};
    const Vec3              forward = s.viewport.camera.forward();
    const bool              flat = drag.nth[1] == 0 && s.viewport.camera.projection == render::Projection::Perspective && std::abs(forward.y) > 0.2f;
    drag.normal = flat ? Vec3{0.f, 1.f, 0.f} : forward;
    const std::optional<Vec3> at = on_plane(s, origin, g_tool.sources[g_tool.places[place].source].pos + g_tool.places[place].move, drag.normal);
    if (!at) return;
    drag.grabbed = *at;
    Vec3 size = size_of(g_tool.box), gap = row.gap;
    for (int i = 0; i < 3; ++i) axis_of(drag.step, i) = agent::row_step(axis_of(gap, i), axis_of(size, i), row.between_edges);
    g_tool.drag = drag;
}

void run_drag(const Shell& s, ImVec2 origin) {
    const Drag drag = *g_tool.drag;
    if (const std::optional<Vec3> at = on_plane(s, origin, drag.grabbed, drag.normal)) {
        Vec3       by = *at - drag.grabbed, step = drag.step, size = size_of(g_tool.box);
        const bool snapping = s.snap != ImGui::GetIO().KeyCtrl;
        for (int i = 0; i < 3; ++i) {
            const u32 nth = drag.nth[static_cast<std::size_t>(i)];
            if (nth == 0) continue;
            const f32 grid = snapping && s.snap_move > 0.f ? s.snap_move : 0.01f;
            const f32 gap = agent::row_gap(axis_of(step, i) + axis_of(by, i) / static_cast<f32>(nth), axis_of(size, i), g_kept.row.between_edges);
            const f32 rounded = std::round(gap / grid) * grid;
            axis_of(g_live.row.gap, i) = gap < 0.f && rounded == 0.f ? -0.01f : rounded;   // zero would turn the row round
        }
    }
    g_tool.is_settled = false;
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
    g_kept.row.gap = g_live.row.gap;
    g_tool.drag.reset();
}

bool tool_open(const Shell&) { return g_tool.job != Job::None && details_taken(); }

void tool_viewport(Shell& s, ImVec2 origin, ImVec2 image, bool pressed, bool) {
    if (g_tool.drag) run_drag(s, origin);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    const ImVec2               mouse = ImGui::GetIO().MousePos;
    std::optional<std::size_t> under;
    float                      under_area = FLT_MAX;
    std::vector<std::optional<Ghost>> ghosts;
    ghosts.reserve(g_tool.places.size());
    for (const agent::CopyPlace& place : g_tool.places) {
        ghosts.push_back(ghost_of(s, origin, place));
        const std::optional<Ghost>& ghost = ghosts.back();
        if (g_tool.job != Job::Row || !ghost || !ImGui::IsWindowHovered()) continue;
        const float area = (ghost->hi.x - ghost->lo.x) * (ghost->hi.y - ghost->lo.y);
        if (mouse.x < ghost->lo.x || mouse.y < ghost->lo.y || mouse.x > ghost->hi.x || mouse.y > ghost->hi.y || area >= under_area) continue;
        under = ghosts.size() - 1;
        under_area = area;
    }
    if (g_tool.drag) under = g_tool.drag->place;
    for (std::size_t i = 0; i < ghosts.size(); ++i)
        if (ghosts[i]) draw_ghost(draw, *ghosts[i], under == i);
    draw->PopClipRect();
    if (under) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (pressed && under && !g_tool.drag) start_drag(s, origin, *under);
}

const ViewportToolRegistration kTool{{"row_tool", tool_open, tool_viewport}};

}  // namespace

void open_row_tool(Shell& s) { open_tool(s, Job::Row, "Row or grid"); }
void open_mirror_tool(Shell& s) { open_tool(s, Job::Mirror, "Mirror"); }
void open_scatter_tool(Shell& s) { open_tool(s, Job::Scatter, "Scatter"); }

}  // namespace echo::shell
