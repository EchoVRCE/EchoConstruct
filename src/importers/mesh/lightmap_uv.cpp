#include <echo/importers/mesh/lightmap_uv.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include <xatlas.h>

namespace echo::importers::mesh {
namespace {

Result<LightmapUvStats> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Warning;
    d.code = std::move(code);
    d.message = std::move(message);
    return Result<LightmapUvStats>(std::vector<Diagnostic>{std::move(d)});
}

// Below this a triangle has no surface to light: about a 0.01 mm sliver on a 1 m edge.
constexpr f32 kMinTriangleArea = 1e-10f;

// xatlas grows a chart over as much smooth surface as its cost allows, and its time goes up
// faster than linearly in chart size: a 100k-triangle torus took 23-70 s in 907 charts, 889 of
// them from the slow piecewise fallback. Capping a chart at this many triangles' share of the
// surface keeps big meshes to 5 s-scale charts and never binds on a mesh with fewer triangles.
constexpr f32 kTrianglesPerChartArea = 2048.f;

f32 triangle_area(Vec3 a, Vec3 b, Vec3 c) {
    const Vec3 ab{b.x - a.x, b.y - a.y, b.z - a.z};
    const Vec3 ac{c.x - a.x, c.y - a.y, c.z - a.z};
    const Vec3 n{ab.y * ac.z - ab.z * ac.y, ab.z * ac.x - ab.x * ac.z, ab.x * ac.y - ab.y * ac.x};
    return 0.5f * std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
}

template <typename T>
bool per_vertex_or_absent(const std::vector<T>& attribute, std::size_t vertices) {
    return attribute.empty() || attribute.size() == vertices;
}

template <typename T>
std::vector<T> gather(const std::vector<T>& attribute, const xatlas::Mesh& out) {
    if (attribute.empty()) return {};
    std::vector<T> result(out.vertexCount);
    for (u32 v = 0; v < out.vertexCount; ++v) result[v] = attribute[out.vertexArray[v].xref];
    return result;
}

struct AtlasDeleter {
    void operator()(xatlas::Atlas* atlas) const { xatlas::Destroy(atlas); }
};

double quantise_unorm16(f32 value) {
    return std::round(static_cast<double>(std::clamp(value, 0.f, 1.f)) * 65535.0) / 65535.0;
}

}  // namespace

Result<LightmapUvStats> generate_lightmap_uv(model::MeshBody& body, std::stop_token stop) {
    const std::size_t vertices = body.positions.size();
    if (vertices == 0 || body.indices.empty() || body.indices.size() % 3 != 0) {
        return refuse("IMP.MESH.LIGHTMAP_UV_NO_TRIANGLES", "the mesh has no triangle list to unwrap");
    }
    if (vertices > 0xFFFFFFFFu || body.indices.size() > 0xFFFFFFFFu) {
        return refuse("IMP.MESH.LIGHTMAP_UV_TOO_BIG", "the mesh is too large to unwrap");
    }
    if (!per_vertex_or_absent(body.normals, vertices) || !per_vertex_or_absent(body.tangents, vertices)
        || !per_vertex_or_absent(body.uv0, vertices) || !per_vertex_or_absent(body.colors_rgba8, vertices)) {
        return refuse("IMP.MESH.LIGHTMAP_UV_ATTRIBUTES",
                      "a vertex attribute of the mesh does not have one entry per position, so a split vertex "
                      "could not copy it");
    }

    LightmapUvStats stats;
    stats.vertices_in = vertices;
    stats.triangles = body.indices.size() / 3;
    std::unique_ptr<bool[]> ignored(new bool[stats.triangles]);
    double surface = 0;
    for (std::size_t t = 0; t < stats.triangles; ++t) {
        const u32 a = body.indices[3 * t], b = body.indices[3 * t + 1], c = body.indices[3 * t + 2];
        if (a >= vertices || b >= vertices || c >= vertices) {
            return refuse("IMP.MESH.LIGHTMAP_UV_INDEX", "a triangle names a vertex the mesh does not have");
        }
        ignored[t] = a == b || b == c || a == c
                     || !(triangle_area(body.positions[a], body.positions[b], body.positions[c]) >= kMinTriangleArea);
        stats.degenerate_triangles += ignored[t] ? 1 : 0;
        if (!ignored[t]) surface += triangle_area(body.positions[a], body.positions[b], body.positions[c]);
    }
    if (stats.degenerate_triangles == stats.triangles) {
        return refuse("IMP.MESH.LIGHTMAP_UV_NO_AREA", "every triangle of the mesh has zero area, so it has no surface to light");
    }

    xatlas::MeshDecl decl;
    decl.vertexPositionData = body.positions.data();
    decl.vertexPositionStride = sizeof(Vec3);
    decl.vertexCount = static_cast<u32>(vertices);
    if (!body.normals.empty()) {
        decl.vertexNormalData = body.normals.data();
        decl.vertexNormalStride = sizeof(Vec3);
    }
    decl.indexData = body.indices.data();
    decl.indexCount = static_cast<u32>(body.indices.size());
    decl.indexFormat = xatlas::IndexFormat::UInt32;
    decl.faceIgnoreData = ignored.get();

    const std::unique_ptr<xatlas::Atlas, AtlasDeleter> atlas(xatlas::Create());
    if (xatlas::AddMesh(atlas.get(), decl) != xatlas::AddMeshError::Success) {
        return refuse("IMP.MESH.LIGHTMAP_UV_UNWRAP", "the unwrapper refused the mesh");
    }
    xatlas::PackOptions pack;
    pack.padding = kLightmapUvPadTexels;
    xatlas::ChartOptions charts;
    if (static_cast<f32>(stats.triangles) > kTrianglesPerChartArea) {
        charts.maxChartArea = static_cast<f32>(surface * kTrianglesPerChartArea / static_cast<double>(stats.triangles));
    }
    if (stop.stop_possible()) {
        xatlas::SetProgressCallback(
            atlas.get(), [](xatlas::ProgressCategory, int, void* token) { return !static_cast<std::stop_token*>(token)->stop_requested(); },
            &stop);
    }
    xatlas::Generate(atlas.get(), charts, pack);
    if (stop.stop_requested()) return refuse("IMP.MESH.LIGHTMAP_UV_CANCELLED", "the unwrap was cancelled");
    if (atlas->meshCount != 1 || atlas->width == 0 || atlas->height == 0 || atlas->meshes[0].chartCount == 0) {
        return refuse("IMP.MESH.LIGHTMAP_UV_UNWRAP", "the unwrapper made no charts for the mesh");
    }
    const xatlas::Mesh& out = atlas->meshes[0];
    // Submesh ranges index the triangle list, so they hold only if every face comes back where it
    // was, made of copies of the same source vertices.
    if (out.indexCount != body.indices.size()) {
        return refuse("IMP.MESH.LIGHTMAP_UV_UNWRAP", "the unwrapper changed the mesh's triangle count");
    }
    for (u32 i = 0; i < out.indexCount; ++i) {
        if (out.indexArray[i] >= out.vertexCount || out.vertexArray[out.indexArray[i]].xref != body.indices[i]) {
            return refuse("IMP.MESH.LIGHTMAP_UV_UNWRAP", "the unwrapper reordered the mesh's triangles");
        }
    }

    const f32 width = static_cast<f32>(atlas->width), height = static_cast<f32>(atlas->height);
    std::vector<Vec2> lightmap(out.vertexCount);
    for (u32 v = 0; v < out.vertexCount; ++v) {
        const xatlas::Vertex& vertex = out.vertexArray[v];
        if (vertex.atlasIndex < 0) continue;
        lightmap[v] = {std::clamp(vertex.uv[0] / width, 0.f, 1.f), std::clamp(vertex.uv[1] / height, 0.f, 1.f)};
    }

    body.positions = gather(body.positions, out);
    body.normals = gather(body.normals, out);
    body.tangents = gather(body.tangents, out);
    body.uv0 = gather(body.uv0, out);
    body.colors_rgba8 = gather(body.colors_rgba8, out);
    body.uv1_lightmap = std::move(lightmap);
    body.indices.assign(out.indexArray, out.indexArray + out.indexCount);

    stats.vertices_out = out.vertexCount;
    stats.charts = out.chartCount;
    stats.atlas_width = atlas->width;
    stats.atlas_height = atlas->height;
    return Result<LightmapUvStats>(stats);
}

LightmapUvCheck check_lightmap_uv(const model::MeshBody& body, u32 resolution, bool first_overlap_only) {
    LightmapUvCheck check;
    const std::size_t vertices = body.positions.size();
    check.count_matches = vertices != 0 && body.uv1_lightmap.size() == vertices;
    if (!check.count_matches || resolution == 0) return check;

    std::vector<double> u(vertices), v(vertices);
    for (std::size_t i = 0; i < vertices; ++i) {
        const Vec2 uv = body.uv1_lightmap[i];
        if (!(uv.x >= 0.f && uv.x <= 1.f && uv.y >= 0.f && uv.y <= 1.f)) ++check.out_of_range;
        u[i] = quantise_unorm16(uv.x) * resolution;
        v[i] = quantise_unorm16(uv.y) * resolution;
    }

    // 0, 1, or 2 meaning "two or more": a texel is counted once however many triangles stack on it.
    std::vector<u8> cover(static_cast<std::size_t>(resolution) * resolution, 0);
    const auto edge = [&](u32 a, u32 b, double px, double py) { return (u[b] - u[a]) * (py - v[a]) - (v[b] - v[a]) * (px - u[a]); };
    for (std::size_t t = 0; t + 2 < body.indices.size(); t += 3) {
        const u32 a = body.indices[t], b = body.indices[t + 1], c = body.indices[t + 2];
        if (a >= vertices || b >= vertices || c >= vertices) continue;
        if (edge(a, b, u[c], v[c]) == 0.0) continue;
        const auto first = [&](double lo) { return static_cast<u32>(std::clamp(std::ceil(lo - 0.5), 0.0, resolution - 1.0)); };
        const auto last = [&](double hi) { return static_cast<u32>(std::clamp(std::floor(hi - 0.5), -1.0, resolution - 1.0) + 1.0); };
        const u32 x0 = first(std::min({u[a], u[b], u[c]})), x1 = last(std::max({u[a], u[b], u[c]}));
        const u32 y0 = first(std::min({v[a], v[b], v[c]})), y1 = last(std::max({v[a], v[b], v[c]}));
        for (u32 y = y0; y < y1; ++y) {
            const double py = y + 0.5;
            for (u32 x = x0; x < x1; ++x) {
                const double px = x + 0.5;
                const double e0 = edge(a, b, px, py), e1 = edge(b, c, px, py), e2 = edge(c, a, px, py);
                if (!((e0 > 0 && e1 > 0 && e2 > 0) || (e0 < 0 && e1 < 0 && e2 < 0))) continue;
                u8& texel = cover[static_cast<std::size_t>(y) * resolution + x];
                if (texel == 1) ++check.overlapping_texels;
                if (first_overlap_only && check.overlapping_texels != 0) return check;
                texel = static_cast<u8>(std::min(texel + 1, 2));
            }
        }
    }
    return check;
}

LightmapUvResult ensure_lightmap_uv(model::MeshBody& body, std::stop_token stop) {
    LightmapUvResult result;
    if (!body.uv1_lightmap.empty()) {
        const LightmapUvCheck source = check_lightmap_uv(body, kLightmapUvCheckResolution, true);
        if (source.ok()) {
            result.origin = LightmapUvOrigin::Source;
            return result;
        }
        result.note = !source.count_matches        ? "the source's second UV set does not have one UV per vertex"
                      : source.out_of_range != 0   ? "the source's second UV set leaves [0,1] at "
                                                         + std::to_string(source.out_of_range) + " vertices"
                                                   : "the source's second UV set overlaps itself";
        result.note += ", so it was replaced by a generated one";
    }
    Result<LightmapUvStats> generated = generate_lightmap_uv(body, stop);
    if (!generated.has_value()) {
        result.cancelled = stop.stop_requested();
        body.uv1_lightmap.clear();
        const auto& diags = generated.diagnostics();
        result.note = diags.empty() ? std::string("the mesh could not be unwrapped") : diags.front().message;
        return result;
    }
    result.origin = LightmapUvOrigin::Generated;
    result.stats = generated.value();
    return result;
}

}  // namespace echo::importers::mesh
