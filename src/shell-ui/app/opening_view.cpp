// Where the camera stands when a map opens: inside the space players use, looking down its length. From outside, a map
// is a dark shell.
#include "opening_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <echo/document-model/gameplay.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/fit_view.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/opening_spot.hpp>

#include "shell.hpp"
#include "viewport_bookmarks.hpp"

namespace echo::shell {
namespace {

namespace gp = model::gameplay;

constexpr f32 kFarEnough = 40.f;     // more open space ahead than this makes a view no better
constexpr f32 kElbowRoom = 1.5f;     // to the nearest surface around the camera
constexpr f32 kShortestSpace = 4.f;  // two ends closer than this give no direction
constexpr f32 kSlant = 0.70710678f;  // 45 degrees up
constexpr f32 kGridLift = 0.05f;    // above the floor it lies on, so it isn't lost in it

Vec3 plus(Vec3 a, Vec3 b, f32 times = 1.f) { return {a.x + b.x * times, a.y + b.y * times, a.z + b.z * times}; }

constexpr std::size_t kViewsKept = 50;

struct KeptView {
    std::string    map;   // a project's path, or the name of a level the game ships
    ui::CameraPose pose;
};

struct LastViews {
    std::filesystem::path   file;
    std::vector<KeptView>   kept;   // newest first
    std::optional<KeptView> drawn;
    std::filesystem::path   drawn_project;
    u64                     drawn_generation{};
};
LastViews g_views;

std::string map_key(const ui::EditorSession& session) {
    if (!session.is_open()) return {};
    if (!session.project_path().empty()) return echo::path_utf8(session.project_path());
    const std::string& level = session.settings().level_name;
    return session.is_stock_name(level) ? level : std::string();
}

bool finite(const ui::CameraPose& p) {
    return std::isfinite(p.eye.x + p.eye.y + p.eye.z) && std::isfinite(p.yaw + p.pitch + p.speed) && p.speed > 0.f;
}

struct PlaySpace {
    Vec3 centre{};
    Vec3 along{};   // unit, level
    f32  half{};
    std::vector<Vec3> pieces;   // the goals and where players start
};

std::vector<Vec3> places_of(const Shell& s, std::span<const ActorId> ids) {
    const auto&       actors = s.controller.document().actors;
    const auto&       world = s.renderer->live_scene().scene().actor_world;
    std::vector<Vec3> places;
    for (const ActorId id : ids) {
        const auto        actor = std::ranges::find(actors, id, &model::Actor::id);
        const std::size_t at = static_cast<std::size_t>(actor - actors.begin());
        if (at < actors.size() && at < world.size()) places.push_back(render::affine_translation(world[at]));
    }
    return places;
}

Vec3 middle(std::span<const Vec3> places) {
    Vec3 sum{};
    for (const Vec3 p : places) sum = plus(sum, p);
    const f32 count = static_cast<f32>(places.size());
    return {sum.x / count, sum.y / count, sum.z / count};
}

std::optional<PlaySpace> between(const Shell& s, std::span<const ActorId> blue, std::span<const ActorId> orange) {
    const std::vector<Vec3> a = places_of(s, blue), b = places_of(s, orange);
    if (a.empty() || b.empty()) return std::nullopt;
    const Vec3 from = middle(a), to = middle(b);
    const Vec3 span{to.x - from.x, 0.f, to.z - from.z};
    const f32  length = std::hypot(span.x, span.z);
    if (length < kShortestSpace) return std::nullopt;
    return PlaySpace{middle(std::array{from, to}), {span.x / length, 0.f, span.z / length}, length * 0.5f, {}};
}

// From goal to goal, else from team to team, else along the longer side of where players start.
std::optional<PlaySpace> play_space(const Shell& s) {
    const gp::Gameplay                  pieces = gp::read_gameplay(s.controller.document());
    std::array<std::vector<ActorId>, 2> goals, spawns;
    std::vector<ActorId>                all;
    for (const gp::Goal& goal : pieces.goals) {
        if (goal.team == gp::Team::Blue || goal.team == gp::Team::Orange) goals[goal.team == gp::Team::Orange].push_back(goal.actor);
    }
    for (const gp::Spawn& spawn : pieces.spawns) {
        if (spawn.team == gp::Team::Blue || spawn.team == gp::Team::Orange) spawns[spawn.team == gp::Team::Orange].push_back(spawn.actor);
        all.push_back(spawn.actor);
    }
    const std::vector<Vec3> places = places_of(s, all);
    std::vector<Vec3>       pieces_at = places;
    for (const std::vector<ActorId>& team : goals) {
        for (const Vec3 goal : places_of(s, team)) pieces_at.push_back(goal);
    }
    for (const auto& ends : {goals, spawns}) {
        if (std::optional<PlaySpace> found = between(s, ends[0], ends[1])) {
            found->pieces = std::move(pieces_at);
            return found;
        }
    }
    if (places.empty()) return std::nullopt;
    Vec3 lo = places.front(), hi = places.front();
    for (const Vec3 p : places) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const f32 wide = hi.x - lo.x, deep = hi.z - lo.z;
    return PlaySpace{middle(std::array{lo, hi}), wide >= deep ? Vec3{1.f, 0.f, 0.f} : Vec3{0.f, 0.f, 1.f}, std::max(wide, deep) * 0.5f, std::move(pieces_at)};
}

f32 free_way(const Shell& s, Vec3 from, Vec3 direction) {
    render::PickFilter what_players_see;
    what_players_see.markers = false;
    what_players_see.hidden_in_game = false;
    const auto hit = s.renderer->live_scene().pick({from, direction}, nullptr, what_players_see);
    return hit ? std::min(hit->distance, kFarEnough) : kFarEnough;
}

// How far one sees from `eye`; nullopt inside something or right against it.
std::optional<f32> openness(const Shell& s, Vec3 eye, Vec3 along) {
    const Vec3 side{-along.z, 0.f, along.x};
    for (const Vec3 d : {along, plus({}, along, -1.f), side, plus({}, side, -1.f), Vec3{0.f, 1.f, 0.f}, Vec3{0.f, -1.f, 0.f}}) {
        if (free_way(s, eye, d) < kElbowRoom) return std::nullopt;
    }
    f32 seen = 0.f;
    for (const f32 turn : {-0.45f, -0.2f, 0.f, 0.2f, 0.45f}) {
        for (const f32 lift : {-0.15f, 0.f, 0.15f}) {
            const Vec3 d = plus(plus(along, side, turn), {0.f, 1.f, 0.f}, lift);
            const f32  length = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            seen += free_way(s, eye, {d.x / length, d.y / length, d.z / length});
        }
    }
    return seen;
}

// A map with nothing built around its middle yet: no walls and no roof.
bool open_all_round(const Shell& s, const PlaySpace& space) {
    const Vec3 eye = plus(space.centre, {0.f, 3.f, 0.f});
    const Vec3 side{-space.along.z, 0.f, space.along.x};
    for (const Vec3 d : {Vec3{0.f, 1.f, 0.f}, side, plus({}, side, -1.f), plus({0.f, kSlant, 0.f}, side, kSlant), plus({0.f, kSlant, 0.f}, side, -kSlant),
                         plus({0.f, kSlant, 0.f}, space.along, kSlant), plus({0.f, kSlant, 0.f}, space.along, -kSlant)}) {
        if (free_way(s, eye, d) < kFarEnough) return false;
    }
    return true;
}

// Under and around the middle, where the disc's own stand is not taken for the floor.
std::optional<f32> floor_height(const Shell& s, const PlaySpace& space) {
    constexpr f32      kAside = 5.f;
    std::optional<f32> lowest;
    for (const Vec3 step : {Vec3{}, Vec3{kAside, 0.f, 0.f}, Vec3{-kAside, 0.f, 0.f}, Vec3{0.f, 0.f, kAside}, Vec3{0.f, 0.f, -kAside}}) {
        const f32 down = free_way(s, plus(space.centre, step), {0.f, -1.f, 0.f});
        if (down < kFarEnough) lowest = std::min(lowest.value_or(space.centre.y), space.centre.y - down);
    }
    return lowest;
}

void look(Shell& s, Vec3 eye, Vec3 target) {
    ViewportView& v = s.viewport;
    v.camera.projection = render::Projection::Perspective;
    v.camera.eye = eye;
    v.camera.look_at(target);
    v.orbit_distance = render::vec3_length(render::vec3_sub(target, eye));
    redraw_viewport(s);
}

// From the side and a little above: one team's end left, the other's right, the middle between them and the floor below.
void look_over(Shell& s, const PlaySpace& space) {
    constexpr f32     kLeastSeen = 4.f;   // around the middle, when the pieces are all in one spot
    const Vec3        side{-space.along.z, 0.f, space.along.x};
    std::vector<Vec3> shown = space.pieces;
    shown.insert(shown.end(), {plus(space.centre, space.along, kLeastSeen), plus(space.centre, space.along, -kLeastSeen)});
    if (const std::optional<f32> floor = floor_height(s, space)) shown.push_back({space.centre.x, *floor, space.centre.z});
    const ViewportView& v = s.viewport;
    render::FlyCamera   camera = v.camera;
    camera.eye = {};
    camera.look_at(plus(plus(plus({}, side, -0.87f), space.along, 0.5f), {0.f, 1.f, 0.f}, -0.36f));
    render::fit_points(camera, shown, v.texture_height != 0 ? static_cast<f32>(v.texture_width) / static_cast<f32>(v.texture_height) : 16.f / 9.f, 1.15f);
    const f32 ahead = render::vec3_dot(render::vec3_sub(space.centre, camera.eye), camera.forward());
    look(s, camera.eye, plus(camera.eye, camera.forward(), ahead));
}

bool g_grid_shown = true;
f32  g_grid_height = 0.f;

}  // namespace

bool grid_shown() { return g_grid_shown; }
f32  grid_height() { return g_grid_height; }

void show_grid(Shell& s, bool on) {
    g_grid_shown = on;
    redraw_viewport(s);
}

void lay_grid(Shell& s) {
    if (!s.renderer || !s.session().is_open()) return;
    const std::optional<PlaySpace> space = play_space(s);
    g_grid_shown = !space || open_all_round(s, *space);
    g_grid_height = 0.f;
    if (space && g_grid_shown) g_grid_height = floor_height(s, *space).value_or(0.f) + kGridLift;
}

bool look_into_map(Shell& s) {
    if (!s.renderer || !s.session().is_open()) return false;
    const std::optional<PlaySpace> space = play_space(s);
    if (!space) return false;
    // The middle between spawn points can lie outside the rooms: in the social lobby it is behind the walls.
    if (const auto spot = ui::opening_spot(s.controller.document(), s.renderer->live_scene())) {
        look(s, spot->eye, plus(spot->eye, spot->ahead, 10.f));
        return true;
    }
    if (open_all_round(s, *space)) {
        look_over(s, *space);
        return true;
    }
    std::optional<Vec3> best;
    f32                 best_seen = 0.f;
    // Back from the middle first, so most of the space lies ahead; a tie keeps the earlier place.
    for (const f32 back : {0.45f, 0.3f, 0.6f, 0.15f, 0.f}) {
        for (const f32 up : {3.f, 1.6f, 6.f, 0.f}) {
            for (const f32 aside : {0.f, 5.f, -5.f}) {
                Vec3 eye = plus(space->centre, space->along, -back * space->half);
                eye = plus(eye, {-space->along.z, 0.f, space->along.x}, aside);
                eye.y += up;
                const std::optional<f32> seen = openness(s, eye, space->along);
                if (!seen || *seen <= best_seen) continue;
                best = eye;
                best_seen = *seen;
            }
        }
    }
    if (!best) return false;
    look(s, *best, plus({best->x, space->centre.y, best->z}, space->along, std::max(space->half, 10.f)));
    return true;
}

void keep_last_views(std::filesystem::path file) {
    g_views = {};
    g_views.file = std::move(file);
    std::ifstream in(g_views.file);
    for (std::string line; g_views.kept.size() < kViewsKept && std::getline(in, line);) {
        std::istringstream fields(line);
        KeptView           view;
        ui::CameraPose&    p = view.pose;
        if (fields >> p.eye.x >> p.eye.y >> p.eye.z >> p.yaw >> p.pitch >> p.speed && fields.get() == '\t'
            && std::getline(fields, view.map) && !view.map.empty() && finite(p)) {
            g_views.kept.push_back(std::move(view));
        }
    }
}

void note_view(Shell& s) {
    if (g_views.file.empty() || s.viewport.camera.projection != render::Projection::Perspective) return;
    const ui::EditorSession& session = s.session();
    if (!g_views.drawn || g_views.drawn_generation != session.generation() || g_views.drawn_project != session.project_path()) {
        g_views.drawn = KeptView{map_key(session), {}};
        g_views.drawn_generation = session.generation();
        g_views.drawn_project = session.project_path();
    }
    g_views.drawn->pose = viewport_pose(s);
}

void leave_view() {
    const std::optional<KeptView> left = std::exchange(g_views.drawn, std::nullopt);
    if (!left || left->map.empty() || !finite(left->pose)) return;
    std::erase_if(g_views.kept, [&](const KeptView& view) { return view.map == left->map; });
    g_views.kept.insert(g_views.kept.begin(), *left);
    if (g_views.kept.size() > kViewsKept) g_views.kept.resize(kViewsKept);
    std::ofstream out(g_views.file, std::ios::trunc);
    for (const KeptView& view : g_views.kept) {
        const ui::CameraPose& p = view.pose;
        out << p.eye.x << ' ' << p.eye.y << ' ' << p.eye.z << ' ' << p.yaw << ' ' << p.pitch << ' ' << p.speed << '\t' << view.map << '\n';
    }
}

bool return_to_view(Shell& s) {
    const std::string map = map_key(s.session());
    const auto        view = std::ranges::find(g_views.kept, map, &KeptView::map);
    if (map.empty() || view == g_views.kept.end()) return false;
    render::FlyCamera& camera = s.viewport.camera;
    camera.projection = render::Projection::Perspective;
    camera.eye = view->pose.eye;
    camera.yaw = view->pose.yaw;
    camera.pitch = view->pose.pitch;
    camera.speed = view->pose.speed;
    redraw_viewport(s);
    return true;
}

}  // namespace echo::shell
