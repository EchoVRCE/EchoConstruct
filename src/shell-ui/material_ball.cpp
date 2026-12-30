#include <ui/material_ball.hpp>

#include <algorithm>
#include <bit>
#include <cmath>

#include <ui/controller.hpp>
#include <ui/material_api.hpp>
#include <ui/preflight.hpp>

namespace echo::ui {
namespace {

Diagnostic refusal(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), "material-ball", std::nullopt};
}

Result<BallShot> failed(std::span<const Diagnostic> diagnostics) {
    Result<BallShot> out;
    for (const Diagnostic& d : diagnostics) out.add(d);
    return out;
}

Result<BallShot> failed(Diagnostic d) {
    const Diagnostic one[] = {std::move(d)};
    return failed(std::span<const Diagnostic>(one));
}

Vec3 view_direction() {
    const f32 n = std::sqrt(1.f + 0.25f + 1.f);
    return {1.f / n, 0.5f / n, 1.f / n};
}

render::FlyCamera framed(Vec3 centre, f32 radius) {
    render::FlyCamera cam;
    const Vec3 d = view_direction();
    // Fits a sphere of `radius` in the 60-degree view with a margin.
    const f32 distance = std::max(radius, 0.05f) * 2.4f;
    cam.eye = {centre.x + d.x * distance, centre.y + d.y * distance, centre.z + d.z * distance};
    cam.look_at(centre);
    return cam;
}

struct V3 {
    f32 x, y, z;
};
V3 cross3(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 unit(V3 a) {
    const f32 n = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    return {a.x / n, a.y / n, a.z / n};
}

// Wound as make_ball_sphere is: cross(p1 - p0, p2 - p0) points along `normal`; v runs along cross(normal, tangent).
void add_quad(render::MeshScene& mesh, V3 centre, V3 normal, V3 tangent, f32 half) {
    const V3  bitangent = cross3(normal, tangent);
    const u32 first = static_cast<u32>(mesh.vertices.size());
    constexpr f32 kCorners[4][2] = {{-1.f, -1.f}, {1.f, -1.f}, {1.f, 1.f}, {-1.f, 1.f}};
    for (const auto& [u, v] : kCorners) {
        render::MeshVertexPNT p;
        p.pos[0] = centre.x + (tangent.x * u + bitangent.x * v) * half;
        p.pos[1] = centre.y + (tangent.y * u + bitangent.y * v) * half;
        p.pos[2] = centre.z + (tangent.z * u + bitangent.z * v) * half;
        p.normal[0] = normal.x;
        p.normal[1] = normal.y;
        p.normal[2] = normal.z;
        p.uv[0] = (u + 1.f) * 0.5f;
        p.uv[1] = (v + 1.f) * 0.5f;
        p.tangent[0] = tangent.x;
        p.tangent[1] = tangent.y;
        p.tangent[2] = tangent.z;
        p.tangent[3] = 1.f;
        mesh.vertices.push_back(p);
    }
    mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 3, first + 1, first + 2, first + 3});
}

template <typename Enum, std::size_t N>
std::optional<Enum> named_in(const std::array<const char*, N>& keys, std::string_view key) {
    for (std::size_t i = 0; i < N; ++i) {
        if (key == keys[i]) return static_cast<Enum>(i);
    }
    return std::nullopt;
}

}  // namespace

std::optional<BallShape> ball_shape_named(std::string_view key) { return named_in<BallShape>(kBallShapeKeys, key); }
std::optional<BallLight> ball_light_named(std::string_view key) { return named_in<BallLight>(kBallLightKeys, key); }

BallLook& preview_look() {
    static BallLook look{.light = BallLight::Neutral};   // in the level's light a material only static objects wear is black
    return look;
}

render::MeshScene ball_mesh(BallShape shape, f32 radius) {
    switch (g_mutant_ball_shape_ignored ? BallShape::Sphere : shape) {
        case BallShape::Sphere: break;
        case BallShape::Cube: {
            render::MeshScene cube;
            cube.vertices.reserve(24);
            cube.indices.reserve(36);
            // Corners on the sphere's radius, so the sphere's framing fits the cube too.
            const f32 half = radius / std::sqrt(3.f);
            constexpr V3 kFaces[6] = {{1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, -1.f, 0.f}, {0.f, 0.f, 1.f}, {0.f, 0.f, -1.f}};
            for (const V3 n : kFaces) {
                const V3 tangent = n.y != 0.f ? V3{1.f, 0.f, 0.f} : unit(cross3({0.f, 1.f, 0.f}, n));
                add_quad(cube, {n.x * half, n.y * half, n.z * half}, n, tangent, half);
            }
            return cube;
        }
        case BallShape::Plane: {
            // Square to the ball's camera, which looks back along view_direction.
            const Vec3 d = view_direction();
            const V3   n{d.x, d.y, d.z};
            render::MeshScene plane;
            add_quad(plane, {0.f, 0.f, 0.f}, n, unit(cross3({0.f, 1.f, 0.f}, n)), radius * 0.8f);
            return plane;
        }
    }
    return render::make_ball_sphere(radius);
}

void apply_ball_look(render::CaptureOptions& options, BallShape shape, BallLight light) {
    if (!options.ball) return;
    if (shape != BallShape::Sphere) options.ball->sphere = ball_mesh(shape, kBallRadius);
    options.ball->neutral_light = light == BallLight::Neutral && !g_mutant_ball_light_ignored;
}

bool ships_as_movable(const model::Document& doc, ActorId id) {
    const model::Actor* actor = model::find_actor(doc, id);
    return actor != nullptr && imported_movable_model(doc, *actor).has_value();
}

Result<BallShot> ball_shot(const EditorController& c, const render::PreviewRenderer& renderer, const BallRequest& req) {
    Result<MaterialGraph> graph = material_graph(c, req.material);
    if (!graph.ok()) return failed(graph.diagnostics());
    return key_ball_shot(renderer, graph.value().summary.key, !graph.value().summary.preview_exact, req);
}

Result<BallShot> key_ball_shot(const render::PreviewRenderer& renderer, u64 key, bool approximate, const BallRequest& req) {
    BallShot shot;
    shot.approximate = approximate;

    const render::LiveScene& live = renderer.live_scene();
    std::span<const u32>     placements;
    if (req.target) {
        const u32 index = live.actor_index(*req.target);
        placements = live.placements_of(index);
        if (placements.empty()) {
            return failed(refusal("UI.BALL.TARGET", "The selected object is not in the viewport."));
        }
    }

    if (req.kind == BallKind::Still) {
        if (!req.target) return failed(refusal("UI.BALL.NO_TARGET", kBallNoTarget));
        Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
        bool hatched = false;
        const std::span<const u32> stale = live.hatched_placements();
        for (const u32 p : placements) {
            const auto box = live.world_bounds(p);
            lo = {std::min(lo.x, box.lo.x), std::min(lo.y, box.lo.y), std::min(lo.z, box.lo.z)};
            hi = {std::max(hi.x, box.hi.x), std::max(hi.y, box.hi.y), std::max(hi.z, box.hi.z)};
            hatched = hatched || std::ranges::find(stale, p) != stale.end();
        }
        const Vec3 centre{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
        const Vec3 half{(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
        shot.camera = framed(centre, std::sqrt(half.x * half.x + half.y * half.y + half.z * half.z));
        shot.options.selection_outline = false;
        shot.options.picture_of = req.target;
        if (g_mutant_ball_still_sphere) shot.options.ball = render::BallPlacement{render::make_ball_sphere(kBallRadius), key, centre};
        if (hatched) shot.why = kBallBakeToSee;
        return Result<BallShot>(std::move(shot));
    }

    Vec3 light_at{};
    if (req.target) {
        // The instance's origin: the point the game's probe and volume rules read.
        const render::GpuInstance& inst = renderer.scene().instances[placements.front()];
        light_at = {inst.world[3], inst.world[7], inst.world[11]};
    } else if (req.at) {
        light_at = *req.at;
    } else {
        return failed(refusal("UI.BALL.NO_POINT", "There is no point to light the ball at."));
    }
    render::BallPlacement ball;
    ball.sphere = ball_mesh(req.shape, kBallRadius);
    ball.material = key;
    ball.light_at = light_at;
    ball.neutral_light = req.light == BallLight::Neutral && !g_mutant_ball_light_ignored;
    shot.camera = framed(light_at, kBallRadius);
    shot.options.selection_outline = false;
    shot.options.ball = std::move(ball);
    return Result<BallShot>(std::move(shot));
}

MaterialBall::MaterialBall(const EditorController& c, render::PreviewRenderer& renderer) : c_(c), renderer_(renderer) {}

void MaterialBall::request(const BallRequest& req) {
    std::optional<Pending>& slot = pending_[static_cast<std::size_t>(req.kind)];
    const bool same = slot && slot->req.material == req.material && slot->req.revision == req.revision
                      && slot->req.target == req.target && slot->req.shape == req.shape && slot->req.light == req.light;
    if (!same) slot = Pending{req, Clock::now()};
}

void MaterialBall::submit(Clock::time_point now) {
    if (now - last_submit_ < kBallInterval) return;
    // A shot costs a material graph and a sphere mesh: build none while the renderer would refuse it.
    if (!g_mutant_ball_ignores_busy && !renderer_.ball_capture_free()) return;
    for (std::optional<Pending>& slot : pending_) {
        if (!slot) continue;
        if (slow_ && now - slot->since < kBallInterval) continue;
        const BallRequest req = slot->req;
        Result<BallShot>  shot = ball_shot(c_, renderer_, req);
        ++shots_built_;
        if (!shot.ok()) {
            slot.reset();
            const std::span<const Diagnostic> d = shot.diagnostics();
            done_.push_back({req, {}, false, d.empty() ? std::string{} : d.front().message});
            continue;
        }
        const auto                         started = Clock::now();
        Result<render::CaptureTicket>      ticket = renderer_.submit_capture(shot.value().camera, kBallSize, kBallSize, shot.value().options);
        last_capture_ms_ = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        if (!ticket.ok()) {
            const std::span<const Diagnostic> d = ticket.diagnostics();
            const bool retry = std::ranges::any_of(d, [](const Diagnostic& x) {
                return x.code == "RND.CAPTURE.BUSY" || x.code == render::kCaptureNotResident;
            });
            if (retry) return;   // the renderer's one slot is taken (or lighting is uploading): next take_done
            slot.reset();
            done_.push_back({req, {}, shot.value().approximate, d.empty() ? std::string{} : d.front().message});
            continue;
        }
        slow_ = slow_ || last_capture_ms_ > kBallSlowCaptureMs;
        last_submit_ = now;
        in_flight_ = InFlight{ticket.value(), req, shot.value().approximate, shot.value().why};
        slot.reset();
        return;
    }
}

std::vector<BallImage> MaterialBall::take_done() {
    if (in_flight_) {
        std::optional<Result<render::CapturedFrame>> frame = renderer_.try_collect(in_flight_->ticket);
        if (frame) {
            const InFlight done = std::move(*in_flight_);
            in_flight_.reset();
            const std::optional<Pending>& newer = pending_[static_cast<std::size_t>(done.req.kind)];
            if (!newer) {
                BallImage image{done.req, {}, done.approximate, done.why};
                if (frame->ok()) image.rgba = std::move(frame->value().rgba);
                else if (!frame->diagnostics().empty()) image.why = frame->diagnostics().front().message;
                done_.push_back(std::move(image));
            }
        }
    }
    if (!in_flight_) submit(Clock::now());
    return std::exchange(done_, {});
}

namespace {

u64 mix(u64 h, u64 v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

u64 mix_text(u64 h, std::string_view text) {
    u64 f = 1469598103934665603ull;
    for (const char ch : text) f = (f ^ static_cast<u8>(ch)) * 1099511628211ull;
    return mix(h, f);
}

}  // namespace

u64 material_fingerprint(const MaterialGraph& graph) {
    const MaterialSummary& m = graph.summary;
    u64 h = mix(mix(mix(m.key, m.base), static_cast<u64>(m.pass)), m.users);
    if (m.display_row) h = mix(mix(h, m.display_row->shaderset), m.display_row->element);
    for (const Socket& socket : graph.sockets) {
        h = mix(mix_text(h, ui::saved_text(socket.id)), socket.enabled);
        if (!g_mutant_thumb_ignores_values) {
            for (u8 i = 0; i < socket.count && i < socket.value.size(); ++i) h = mix(h, std::bit_cast<u32>(socket.value[i]));
        }
        if (socket.bound) h = mix_text(h, ui::saved_text(*socket.bound));
    }
    return h;
}

BallThumbnails::BallThumbnails(const EditorController& c, render::PreviewRenderer& renderer, WhereFn where)
    : c_(c), where_(std::move(where)), ball_(c, renderer) {}

const BallThumbnails::Picture& BallThumbnails::get(ResourceId material, u64 doc_revision) {
    Entry& e = entries_[material];
    if (e.checked_revision != doc_revision) {
        e.checked_revision = doc_revision;
        Result<MaterialGraph> graph = material_graph(c_, material);
        if (!graph.ok()) {
            const std::span<const Diagnostic> d = graph.diagnostics();
            e.picture = {{}, d.empty() ? std::string("No preview.") : d.front().message, false, ++serial_};
            e.drawn_fingerprint = e.fingerprint = 0;
            return e.picture;
        }
        e.key = graph.value().summary.key;
        e.fingerprint = material_fingerprint(graph.value());
    }
    if (e.drawn_fingerprint != e.fingerprint && !e.queued) {
        e.queued = true;
        queue_.push_back(material);
    }
    return e.picture;
}

void BallThumbnails::clear() {
    entries_.clear();
    queue_.clear();
}

void BallThumbnails::update() {
    for (BallImage& image : ball_.take_done()) {
        if (!asked_ || image.req.material != *asked_) continue;
        const auto found = entries_.find(*asked_);
        asked_.reset();
        if (found == entries_.end()) continue;
        Entry& e = found->second;
        e.drawn_fingerprint = image.req.revision;
        e.picture = {std::move(image.rgba), std::move(image.why), image.approximate, ++serial_};
    }
    while (!asked_ && !queue_.empty()) {
        const ResourceId material = queue_.front();
        queue_.pop_front();
        Entry& e = entries_[material];
        e.queued = false;
        if (e.drawn_fingerprint == e.fingerprint) continue;
        const auto [target, at] = where_ ? where_(e.key) : std::pair<std::optional<ActorId>, std::optional<Vec3>>{};
        ball_.request({.material = material, .revision = e.fingerprint, .kind = BallKind::Moving, .target = target, .at = at, .light = BallLight::Neutral});
        asked_ = material;
        ++asked_count_;
    }
}

}  // namespace echo::ui
