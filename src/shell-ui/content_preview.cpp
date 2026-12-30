#include <ui/content_preview.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/fit_view.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {

std::string_view thumbnail_lighting_name(render::ThumbnailLighting lighting) {
    switch (lighting) {
    case render::ThumbnailLighting::Off: return "level";
    case render::ThumbnailLighting::Fullbright: return "fullbright";
    case render::ThumbnailLighting::TopSun: return "top-sun";
    case render::ThumbnailLighting::WorkLight: return "work-light";
    }
    return "unknown";
}

namespace {

// What the picture is of: everything, or the largest piece when the pieces lie so far apart that none would show.
Aabb framed_part(const render::PreviewRenderer& renderer, const Aabb& all, std::size_t placements) {
    constexpr f32 kSpreadOut = 4.f;
    const auto diagonal = [](const Aabb& b) { return std::hypot(b.hi.x - b.lo.x, b.hi.y - b.lo.y, b.hi.z - b.lo.z); };
    Aabb largest = all;
    f32  size = 0.f;
    for (u32 i = 0; i < placements; ++i) {
        if (renderer.live_scene().is_marker(i)) continue;
        const Aabb part = renderer.live_scene().world_bounds(i);
        if (diagonal(part) <= size) continue;
        largest = part;
        size = diagonal(part);
    }
    return diagonal(all) > kSpreadOut * size ? largest : all;
}

model::Document alone(const model::Document& donor, std::span<const u64> nodeids) {
    model::Document doc;
    for (const u64 nodeid : nodeids) {
        const model::Actor* actor = model::find_actor_by_nodeid(donor, static_cast<ActorNameHash>(nodeid));
        if (actor == nullptr) continue;
        doc.actors.push_back(*actor);
        doc.actors.back().parent.reset();   // actor transforms are world transforms: a group keeps its layout
    }
    if (doc.actors.size() == 1) doc.actors.back().transform.pos = {0.f, 0.f, 0.f};
    return doc;
}

struct Triangle {
    Vec3 a, b, c;
};

// Enough of the drawn triangles to choose a view by.
std::vector<Triangle> sample_triangles(const render::MeshScene& mesh) {
    constexpr u64         kEnough = 20'000;
    const u64             step = std::max<u64>(1, mesh.triangles_drawn / kEnough);
    std::vector<Triangle> out;
    u64                   at = 0;
    for (const render::MeshBatch& batch : mesh.batches) {
        for (u32 i = 0; i < batch.instance_count; ++i) {
            const f32* m = mesh.instances[batch.first_instance + i].world;
            const auto vertex = [&](u32 index) {
                const f32* p = mesh.vertices[static_cast<std::size_t>(batch.base_vertex + static_cast<i64>(mesh.indices[index]))].pos;
                return Vec3{m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3], m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7],
                            m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11]};
            };
            for (u32 t = 0; t + 2 < batch.index_count; t += 3, ++at) {
                if (at % step == 0) out.push_back({vertex(batch.first_index + t), vertex(batch.first_index + t + 1), vertex(batch.first_index + t + 2)});
            }
        }
    }
    return out;
}

// The direction most of the prop's surface faces, looking down on it a little where that shows as much: a wall or a
// screen is seen from its front, a floor from above, and neither along its edge.
void turn_to_best_side(render::FlyCamera& camera, std::span<const Triangle> triangles) {
    constexpr int                              kTurns = 16;
    static constexpr std::array<std::array<f32, 2>, 3> kPitches{{{-0.42f, 1.f}, {-0.95f, 0.8f}, {0.42f, 0.6f}}};   // and how much each is liked
    std::vector<Vec3> faces;   // the normal, as long as twice the area
    faces.reserve(triangles.size());
    for (const Triangle& t : triangles) faces.push_back(render::vec3_cross(render::vec3_sub(t.b, t.a), render::vec3_sub(t.c, t.a)));
    f32 best = -1.f;
    for (const auto& [pitch, liked] : kPitches) {
        for (int turn = 0; turn < kTurns; ++turn) {
            render::FlyCamera tried;
            tried.yaw = 6.2831853f * (static_cast<f32>(turn) + 0.5f) / kTurns;   // never square on: depth would be lost
            tried.pitch = pitch;
            const Vec3 forward = tried.forward();
            f32        shown = 0.f;
            for (const Vec3 face : faces) shown += std::max(0.f, -render::vec3_dot(face, forward));
            if (shown * liked <= best) continue;
            best = shown * liked;
            camera.yaw = tried.yaw;
            camera.pitch = pitch;
        }
    }
}

struct Seen {
    std::vector<u8> rgba;   // on its backdrop, half the frame's size
    f32             share{};   // of the frame the prop covers and stands off its backdrop
};

// The frame at half its size, the empty part filled with a backdrop the prop stands off from.
Seen on_backdrop(const render::CapturedFrame& frame) {
    using Rgb = std::array<int, 3>;
    constexpr Rgb kDark{56, 61, 71}, kLight{186, 193, 203};
    const auto    luma = [](const u8* p) { return (p[0] * 54 + p[1] * 183 + p[2] * 19) / 256; };
    const std::size_t pixels = std::size_t{frame.width} * frame.height;
    const auto        drawn = [&](std::size_t i) { return frame.draw_ids[i] != 0 || frame.translucent_draw_ids[i] != 0; };
    const auto        solid = [&](std::size_t i) { return frame.draw_ids[i] != 0 && frame.translucent_draw_ids[i] == 0; };
    u64 light = 0, solids = 0;
    for (std::size_t i = 0; i < pixels; ++i) {
        if (!solid(i)) continue;
        light += static_cast<u64>(luma(&frame.rgba[i * 4]));
        ++solids;
    }
    // Something see-through already holds the frame's own dark backdrop in its colours.
    const Rgb  backdrop = solids > pixels / 100 && light < solids * 80 ? kLight : kDark;
    const int  backdrop_luma = (backdrop[0] * 54 + backdrop[1] * 183 + backdrop[2] * 19) / 256;
    Seen       out;
    std::size_t telling = 0;
    const u32  width = frame.width / 2, height = frame.height / 2;
    out.rgba.resize(std::size_t{width} * height * 4);
    for (u32 y = 0; y < height; ++y) {
        for (u32 x = 0; x < width; ++x) {
            Rgb sum{};
            for (const u32 corner : {0u, 1u, 2u, 3u}) {
                const std::size_t i = std::size_t{y * 2 + corner / 2} * frame.width + x * 2 + corner % 2;
                const u8*         p = &frame.rgba[i * 4];
                const bool        has = drawn(i);
                for (std::size_t c = 0; c < 3; ++c) sum[c] += has ? p[c] : backdrop[c];
                telling += has && std::abs(luma(p) - backdrop_luma) > 12;
            }
            u8* to = &out.rgba[(std::size_t{y} * width + x) * 4];
            for (std::size_t c = 0; c < 3; ++c) to[c] = static_cast<u8>(sum[c] / 4);
            to[3] = 255;
        }
    }
    out.share = static_cast<f32>(telling) / static_cast<f32>(pixels);
    return out;
}

// Empty when nothing of the props can be seen; nullopt when the renderer failed.
std::optional<std::vector<u8>> picture_of(render::PreviewRenderer& renderer, const model::Document& props, const render::MeshSources& sources,
                                          ViewportAssets& assets, u32 edge) {
    if (!renderer.set_scene(render::build_scene(props, 1)).ok()) return std::nullopt;
    render::MeshScene mesh = render::build_mesh_scene(renderer.scene(), sources);
    if (!mesh.has_bounds) return std::vector<u8>{};
    std::vector<Triangle> triangles = sample_triangles(mesh);
    const Aabb            all = mesh.bounds;
    render::MaterialScene materials = render::build_material_scene(mesh, assets.material_sources());
    if (!renderer.set_mesh_scene(std::move(mesh)).ok()) return std::nullopt;
    const Aabb part = framed_part(renderer, all, props.actors.size());
    const auto inside = [&part](Vec3 p) {
        constexpr f32 kSlack = 0.01f;
        return p.x >= part.lo.x - kSlack && p.x <= part.hi.x + kSlack && p.y >= part.lo.y - kSlack && p.y <= part.hi.y + kSlack && p.z >= part.lo.z - kSlack && p.z <= part.hi.z + kSlack;
    };
    std::erase_if(triangles, [&](const Triangle& t) { return !inside(t.a) || !inside(t.b) || !inside(t.c); });
    if (triangles.empty()) return std::vector<u8>{};

    render::FlyCamera camera;
    turn_to_best_side(camera, triangles);
    camera.znear = 0.005f;   // some buttons are a few centimetres wide
    std::vector<Vec3> corners;
    corners.reserve(triangles.size() * 3);
    for (const Triangle& t : triangles) corners.insert(corners.end(), {t.a, t.b, t.c});
    render::FlyCamera middle = camera;   // sees the middle 4:3 of the square
    middle.fovy = 2.f * std::atan(std::tan(camera.fovy * 0.5f) / kPropPictureAspect);
    render::fit_points(middle, corners, kPropPictureAspect);
    camera.eye = middle.eye;
    camera.zfar = middle.zfar;

    renderer.set_view_layers(0);   // no grid, axes or marker cubes
    renderer.set_unscripted_instance_models(true);   // the game shows these once a script makes them
    const auto look = [&](render::ThumbnailLighting lighting) -> std::optional<Seen> {
        renderer.set_thumbnail_lighting(lighting);
        Result<render::CapturedFrame> frame = renderer.capture(camera, edge * 2, edge * 2, {.selection_outline = false, .draw_ids = true});
        if (!frame.has_value() || frame.value().rgba.empty()) return std::nullopt;
        return on_backdrop(frame.value());
    };
    constexpr f32 kTooFaint = 0.01f;
    if (!renderer.set_material_scene(std::move(materials)).ok()) return std::nullopt;
    std::optional<Seen> seen = look(kContentPreviewLighting);
    if (!seen) return std::nullopt;
    if (seen->share < kTooFaint) {
        if (!renderer.set_material_scene({}).ok()) return std::nullopt;
        std::optional<Seen> solid = look(render::ThumbnailLighting::TopSun);
        if (!solid) return std::nullopt;
        if (solid->share > seen->share) seen = std::move(solid);
    }
    return seen->share > 0.f ? std::move(seen->rgba) : std::vector<u8>{};
}

}  // namespace

std::optional<render::CapturedFrame> render_content_preview(render::PreviewRenderer& renderer, const importers::LoadedLevel& donor,
                                                            ViewportAssets& assets, std::span<const u64> nodeids, u32 edge,
                                                            render::ThumbnailLighting lighting, bool draw_ids) {
    const model::Document props = alone(donor.doc, nodeids);
    if (props.actors.empty()) return render::CapturedFrame{};
    if (!renderer.set_scene(render::build_scene(props, 1)).ok()) return std::nullopt;
    render::MeshScene mesh = render::build_mesh_scene(renderer.scene(), assets.mesh_sources());
    if (!mesh.has_bounds) return render::CapturedFrame{};
    const Aabb bounds = mesh.bounds;
    render::MaterialScene materials = render::build_material_scene(mesh, assets.material_sources());
    if (!renderer.set_mesh_scene(std::move(mesh)).ok() || !renderer.set_material_scene(std::move(materials)).ok()) return std::nullopt;
    renderer.set_view_layers(0);   // no grid, axes or marker cubes
    renderer.set_thumbnail_lighting(lighting);
    render::FlyCamera camera;
    camera.yaw = 0.785f;
    camera.pitch = -0.42f;
    camera.frame(framed_part(renderer, bounds, props.actors.size()), 1.f);
    Result<render::CapturedFrame> frame = renderer.capture(camera, edge, edge, {.selection_outline = false, .draw_ids = draw_ids});
    if (!frame.has_value() || frame.value().rgba.empty()) return std::nullopt;
    return std::move(frame.value());
}

std::optional<std::vector<u8>> prop_picture(render::PreviewRenderer& renderer, const importers::LoadedLevel& donor, ViewportAssets& assets,
                                            std::span<const u64> nodeids, u32 edge) {
    model::Document props = alone(donor.doc, nodeids);
    if (props.actors.empty()) return std::vector<u8>{};
    render::MeshSources            sources = assets.mesh_sources();
    std::optional<std::vector<u8>> at_rest = picture_of(renderer, props, sources, assets, edge);
    if (!at_rest || !at_rest->empty()) return at_rest;

    // Nothing to see until a script shows it: drawn the way it looks then.
    if (const Result<CsNameHash> script = script::script_component_system(); script.has_value()) {
        for (model::Actor& actor : props.actors)
            std::erase_if(actor.components, [&](const model::ComponentInstance& row) { return row.system == script.value(); });
    }
    sources.draw_unposed_skinned = sources.draw_hidden_at_rest = true;
    return picture_of(renderer, props, sources, assets, edge);
}

}  // namespace echo::ui
