#include <echo/codecs/mesh_cut.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include <echo/codecs/box_cut.hpp>

namespace echo::codecs {
namespace {

std::uint32_t read_index(const std::uint8_t* p, std::uint32_t stride) noexcept {
    if (stride == 2) {
        std::uint16_t v;
        std::memcpy(&v, p, 2);
        return v;
    }
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

void write_index(std::uint8_t* p, std::uint32_t stride, std::uint32_t value) noexcept {
    if (stride == 2) {
        const auto v = static_cast<std::uint16_t>(value);
        std::memcpy(p, &v, 2);
    } else {
        std::memcpy(p, &value, 4);
    }
}

using Element = std::array<float, 4>;

Element read_element(const MeshVertexElement& e, const std::uint8_t* record) {
    Element out{};
    const std::uint8_t* at = record + e.offset;
    for (int c = 0; c < std::min<int>(e.components, 4); ++c) {
        switch (static_cast<MeshCompType>(e.type)) {
        case MeshCompType::Unorm8: out[c] = at[c] / 255.0f; break;
        case MeshCompType::Unorm16: {
            std::uint16_t v;
            std::memcpy(&v, at + c * 2, 2);
            out[c] = v / 65535.0f;
            break;
        }
        case MeshCompType::Snorm16: {
            std::int16_t v;
            std::memcpy(&v, at + c * 2, 2);
            out[c] = std::max(v / 32767.0f, -1.0f);
            break;
        }
        case MeshCompType::Float32: std::memcpy(&out[c], at + c * 4, 4); break;
        }
    }
    return out;
}

void write_element(const MeshVertexElement& e, std::uint8_t* record, const Element& value) {
    std::uint8_t* at = record + e.offset;
    for (int c = 0; c < std::min<int>(e.components, 4); ++c) {
        switch (static_cast<MeshCompType>(e.type)) {
        case MeshCompType::Unorm8: at[c] = static_cast<std::uint8_t>(std::lround(std::clamp(value[c], 0.0f, 1.0f) * 255.0f)); break;
        case MeshCompType::Unorm16: {
            const auto v = static_cast<std::uint16_t>(std::lround(std::clamp(value[c], 0.0f, 1.0f) * 65535.0f));
            std::memcpy(at + c * 2, &v, 2);
            break;
        }
        case MeshCompType::Snorm16: {
            const auto v = static_cast<std::int16_t>(std::lround(std::clamp(value[c], -1.0f, 1.0f) * 32767.0f));
            std::memcpy(at + c * 2, &v, 2);
            break;
        }
        case MeshCompType::Float32: std::memcpy(at + c * 4, &value[c], 4); break;
        }
    }
}

bool unsigned_type(const MeshVertexElement& e) {
    return e.type == static_cast<std::uint8_t>(MeshCompType::Unorm8) || e.type == static_cast<std::uint8_t>(MeshCompType::Unorm16);
}

// A direction element (normal, tangent) as a signed vector: unorm formats store v * 0.5 + 0.5.
Vec3 direction_of(const MeshVertexElement& e, const Element& v) {
    const float k = unsigned_type(e) ? 2.0f : 1.0f, b = unsigned_type(e) ? -1.0f : 0.0f;
    return {v[0] * k + b, v[1] * k + b, v[2] * k + b};
}

void store_direction(const MeshVertexElement& e, Element& v, Vec3 d) {
    const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len > 1e-12f) d = {d.x / len, d.y / len, d.z / len};
    const float k = unsigned_type(e) ? 0.5f : 1.0f, b = unsigned_type(e) ? 0.5f : 0.0f;
    v[0] = d.x * k + b;
    v[1] = d.y * k + b;
    v[2] = d.z * k + b;
}

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 scaled(Vec3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
Vec3 unit(Vec3 v) {
    const float length = std::sqrt(dot(v, v));
    return length > 0.0f ? scaled(v, 1.0f / length) : v;
}

Result<model::MeshBody> refuse_body(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "MeshBody";
    return Result<model::MeshBody>(std::vector<Diagnostic>{std::move(d)});
}

// A made vertex's attribute: its corners' values weighted. Corners with no weight are skipped, and the weights left
// are renormalised, so a cap corner extrapolated off its triangle still lands on a convex blend.
template <class T, class Mix>
T blend_of(const std::vector<T>& values, const CutVertex& cv, Mix mix) {
    float total = 0.0f;
    for (int k = 0; k < 3; ++k) total += std::max(cv.weight[k], 0.0f);
    T out{};
    for (int k = 0; k < 3; ++k) {
        if (cv.weight[k] > 0.0f) out = mix(out, values[cv.corner[k]], cv.weight[k] / total);
    }
    return out;
}

}  // namespace

bool cut_mesh_row(CutRow& row, std::span<const model::ModelCut> cuts, RowCutStats& stats, std::string& error) {
    const MeshVertexBuffer& vb = row.vertex_buffer;
    const MeshVertexElement* position = vb.find(MeshUsage::Position, 0);
    if (position == nullptr || position->type != static_cast<std::uint8_t>(MeshCompType::Float32) || position->components < 3 || position->stream >= 4) {
        error = "the row has no float3 position to cut";
        return false;
    }
    const MeshVertexElement* normal = vb.find(MeshUsage::Normal, 0);
    const std::uint32_t old_count = vb.vertex_count;
    std::array<std::uint32_t, 4> record{};
    std::array<std::vector<std::uint8_t>, 4> records;
    for (std::uint32_t s = 0; s < 4; ++s) {
        record[s] = vb.vertex_size(s);
        if (record[s] == 0 || vb.stream_vertices[s] == 0) continue;
        const std::size_t bytes = std::size_t{record[s]} * old_count;
        if (vb.stream_offset[s] + bytes > row.vertices.size()) {
            error = "the row's stream " + std::to_string(s) + " runs past its buffer";
            return false;
        }
        records[s].assign(row.vertices.begin() + vb.stream_offset[s], row.vertices.begin() + static_cast<std::ptrdiff_t>(vb.stream_offset[s] + bytes));
    }
    if (records[position->stream].empty()) {
        error = "the row's position stream holds no records";
        return false;
    }
    const auto record_of = [&](std::uint32_t s, std::uint32_t v) { return records[s].data() + std::size_t{v} * record[s]; };

    std::vector<Vec3> positions(old_count);
    for (std::uint32_t v = 0; v < old_count; ++v) std::memcpy(&positions[v], record_of(position->stream, v) + position->offset, sizeof(Vec3));
    const std::uint32_t stride = row.index_stride;
    std::vector<std::uint32_t> indices(row.indices.size() / stride);
    for (std::size_t i = 0; i < indices.size(); ++i) indices[i] = read_index(row.indices.data() + i * stride, stride);
    std::vector<std::uint32_t> draw_of(indices.size() / 3, UINT32_MAX);
    for (std::uint32_t d = 0; d < row.draws.size(); ++d) {
        if (!row.draw_alive[d]) continue;
        const std::uint32_t first = row.draws[d].first_index / 3, end = first + row.draws[d].index_count / 3;
        for (std::uint32_t t = first; t < end && t < draw_of.size(); ++t) draw_of[t] = d;
    }
    std::vector<VertexSource> sources = row.sources;
    sources.resize(old_count);

    bool changed = false;
    for (const model::ModelCut& cut : cuts) {
        const BoxCutResult r = box_cut(positions, indices, cut.box, cut.caps);
        if (r.replaced_count == 0) continue;
        changed = true;
        stats.replaced += r.replaced_count;
        stats.pieces += static_cast<std::uint32_t>(r.pieces.size());
        stats.caps += static_cast<std::uint32_t>(r.caps.size());
        stats.open_chains += r.open_chains;

        // How this row's normals sit against its winding, read on a triangle the cut replaced.
        float facing = 1.0f;
        for (std::size_t t = 0; t < r.replaced.size() && normal != nullptr; ++t) {
            if (!r.replaced[t]) continue;
            const Vec3 a = positions[indices[t * 3]], b = positions[indices[t * 3 + 1]], c = positions[indices[t * 3 + 2]];
            Vec3 n{};
            for (int k = 0; k < 3; ++k) {
                const Vec3 d = direction_of(*normal, read_element(*normal, record_of(normal->stream, indices[t * 3 + k])));
                n = {n.x + d.x, n.y + d.y, n.z + d.z};
            }
            const float along = dot(n, cross(sub(b, a), sub(c, a)));
            if (along == 0.0f) continue;
            facing = along > 0 ? 1.0f : -1.0f;
            break;
        }
        // A cap's normal: its face's normal turned the way the cap winds, times the row's facing.
        std::array<Vec3, 6> cap_normal{};
        for (const CutTriangle& cap : r.caps) {
            const CutVertex& v0 = r.vertices[cap.vertex[0]];
            const Vec3 w = cross(sub(r.vertices[cap.vertex[1]].position, v0.position), sub(r.vertices[cap.vertex[2]].position, v0.position));
            const Vec3 face = box_face_normal(cut.box, v0.cap_face);
            cap_normal[v0.cap_face] = scaled(face, dot(w, face) >= 0 ? facing : -facing);
        }

        const auto base = static_cast<std::uint32_t>(positions.size());
        for (const CutVertex& cv : r.vertices) {
            std::size_t heavy = 0;
            for (std::size_t k = 1; k < 3; ++k) {
                if (cv.weight[k] > cv.weight[heavy]) heavy = k;
            }
            const std::uint32_t self = static_cast<std::uint32_t>(positions.size());
            for (std::uint32_t s = 0; s < 4; ++s) {
                if (records[s].empty()) continue;
                records[s].resize(records[s].size() + record[s]);
                std::memcpy(record_of(s, self), record_of(s, cv.corner[heavy]), record[s]);
            }
            const bool cap = cv.cap_face >= 0;
            if (cv.weight[heavy] < 1.0f || cap) {
                for (const MeshVertexElement& e : vb.elements) {
                    if (e.stream >= 4 || records[e.stream].empty()) continue;
                    Element blend{};
                    for (std::size_t k = 0; k < 3; ++k) {
                        if (cv.weight[k] <= 0.0f) continue;
                        const Element v = read_element(e, record_of(e.stream, cv.corner[k]));
                        for (int c = 0; c < 4; ++c) blend[c] += cv.weight[k] * v[c];
                    }
                    const auto usage = static_cast<MeshUsage>(e.usage);
                    if ((usage == MeshUsage::Position || usage == MeshUsage::PrevPosition) && e.type == static_cast<std::uint8_t>(MeshCompType::Float32)) {
                        blend[0] = cv.position.x;
                        blend[1] = cv.position.y;
                        blend[2] = cv.position.z;
                    } else if (usage == MeshUsage::Normal && e.components >= 3) {
                        store_direction(e, blend, cap ? cap_normal[cv.cap_face] : direction_of(e, blend));
                    } else if (usage == MeshUsage::Tangent && e.components >= 3) {
                        Vec3 t = direction_of(e, blend);
                        if (cap) {
                            const Vec3 n = cap_normal[cv.cap_face];
                            t = sub(t, scaled(n, dot(t, n)));
                            if (dot(t, t) < 1e-8f) t = std::abs(n.x) < 0.9f ? cross(n, Vec3{1, 0, 0}) : cross(n, Vec3{0, 1, 0});
                        }
                        const Element heavy_value = read_element(e, record_of(e.stream, cv.corner[heavy]));
                        store_direction(e, blend, t);
                        blend[3] = heavy_value[3];
                    }
                    write_element(e, record_of(e.stream, self), blend);
                }
            }
            positions.push_back(cv.position);
            sources.push_back(sources[cv.corner[heavy]]);
        }

        std::vector<std::vector<std::uint32_t>> by_draw(row.draws.size());
        for (std::size_t t = 0; t < r.replaced.size(); ++t) {
            if (r.replaced[t] || draw_of[t] == UINT32_MAX) continue;
            by_draw[draw_of[t]].insert(by_draw[draw_of[t]].end(), {indices[t * 3], indices[t * 3 + 1], indices[t * 3 + 2]});
        }
        for (const auto* list : {&r.pieces, &r.caps}) {
            for (const CutTriangle& tri : *list) {
                const std::uint32_t d = draw_of[tri.source];
                if (d == UINT32_MAX) continue;
                by_draw[d].insert(by_draw[d].end(), {base + tri.vertex[0], base + tri.vertex[1], base + tri.vertex[2]});
            }
        }
        indices.clear();
        draw_of.clear();
        for (std::uint32_t d = 0; d < by_draw.size(); ++d) {
            indices.insert(indices.end(), by_draw[d].begin(), by_draw[d].end());
            draw_of.insert(draw_of.end(), by_draw[d].size() / 3, d);
        }
    }
    if (!changed) return true;

    // Lay the vertices out draw by draw, each draw's in their old order, dropping the ones nothing uses.
    std::vector<std::uint32_t> remap(positions.size(), UINT32_MAX);
    std::vector<std::uint32_t> order;
    std::vector<std::uint32_t> out_indices(indices.size());
    std::vector<MeshDraw> draws = row.draws;
    std::vector<std::uint8_t> alive = row.draw_alive;
    std::size_t cursor = 0;
    for (std::uint32_t d = 0; d < draws.size(); ++d) {
        if (!alive[d]) continue;
        const std::size_t first = cursor;
        while (cursor < draw_of.size() && draw_of[cursor] == d) ++cursor;
        if (cursor == first) {
            alive[d] = 0;
            continue;
        }
        std::vector<std::uint32_t> used(indices.begin() + static_cast<std::ptrdiff_t>(first * 3), indices.begin() + static_cast<std::ptrdiff_t>(cursor * 3));
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
        draws[d].first_vertex = static_cast<std::uint32_t>(order.size());
        draws[d].vertex_count = static_cast<std::uint32_t>(used.size());
        for (std::uint32_t v : used) {
            remap[v] = static_cast<std::uint32_t>(order.size());
            order.push_back(v);
        }
        for (std::size_t i = first * 3; i < cursor * 3; ++i) out_indices[i] = remap[indices[i]];
        draws[d].first_index = static_cast<std::uint32_t>(first * 3);
        draws[d].index_count = static_cast<std::uint32_t>((cursor - first) * 3);
    }
    if (stride == 2 && order.size() > 0xFFFF) {
        error = "the cut row needs " + std::to_string(order.size()) + " vertices, more than its 16-bit indices reach";
        return false;
    }

    const auto new_count = static_cast<std::uint32_t>(order.size());
    MeshVertexBuffer out_vb = vb;
    out_vb.vertex_count = new_count;
    std::array<std::uint32_t, 4> streams{};
    std::uint32_t occupied = 0;
    for (std::uint32_t s = 0; s < 4; ++s) {
        if (!records[s].empty()) streams[occupied++] = s;
        if (vb.stream_vertices[s] == old_count) out_vb.stream_vertices[s] = new_count;
    }
    std::sort(streams.begin(), streams.begin() + occupied, [&](std::uint32_t a, std::uint32_t b) { return vb.stream_offset[a] < vb.stream_offset[b]; });
    std::size_t bytes = 0;
    for (std::uint32_t i = 0; i < occupied; ++i) {
        out_vb.stream_offset[streams[i]] = static_cast<std::uint32_t>(bytes);
        bytes += std::size_t{record[streams[i]]} * new_count;
    }
    std::vector<std::uint8_t> vertices(bytes);
    for (std::uint32_t i = 0; i < occupied; ++i) {
        const std::uint32_t s = streams[i];
        for (std::uint32_t v = 0; v < new_count; ++v) {
            std::memcpy(vertices.data() + out_vb.stream_offset[s] + std::size_t{v} * record[s], record_of(s, order[v]), record[s]);
        }
    }
    row.indices.assign(out_indices.size() * stride, 0);
    for (std::size_t i = 0; i < out_indices.size(); ++i) write_index(row.indices.data() + i * stride, stride, out_indices[i]);
    row.vertex_buffer = out_vb;
    row.vertices = std::move(vertices);
    row.sources.resize(new_count);
    for (std::uint32_t v = 0; v < new_count; ++v) row.sources[v] = sources[order[v]];
    row.draws = std::move(draws);
    row.draw_alive = std::move(alive);
    return true;
}

Result<model::MeshBody> cut_mesh_body(const model::MeshBody& body, const model::ModelCut& cut, RowCutStats& stats) {
    const std::size_t vertex_count = body.positions.size();
    if (body.indices.size() % 3 != 0) {
        return refuse_body("MESH.CUT.INDICES", "the index list holds " + std::to_string(body.indices.size()) + " entries, not whole triangles");
    }
    for (const std::uint32_t v : body.indices) {
        if (v >= vertex_count) {
            return refuse_body("MESH.CUT.INDEX_RANGE", "the mesh indexes vertex " + std::to_string(v) + " of " + std::to_string(vertex_count));
        }
    }
    const std::pair<std::size_t, const char*> arrays[] = {{body.normals.size(), "normals"}, {body.tangents.size(), "tangents"},
                                                          {body.uv0.size(), "uv0"}, {body.uv1_lightmap.size(), "uv1_lightmap"},
                                                          {body.colors_rgba8.size(), "colors_rgba8"}};
    for (const auto& [size, name] : arrays) {
        if (size != 0 && size != vertex_count) {
            return refuse_body("MESH.CUT.ATTRIBUTE_COUNT", std::string(name) + " holds " + std::to_string(size) + " entries for "
                                                               + std::to_string(vertex_count) + " vertices");
        }
    }
    const std::size_t triangles = body.indices.size() / 3;
    const auto loose = static_cast<std::uint32_t>(body.submeshes.size());   // triangles no submesh covers
    std::vector<std::uint32_t> submesh_of(triangles, loose);
    for (std::uint32_t s = 0; s < body.submeshes.size(); ++s) {
        const model::MeshSubmesh& sm = body.submeshes[s];
        if (sm.first_index % 3 != 0 || sm.index_count % 3 != 0 || std::uint64_t{sm.first_index} + sm.index_count > body.indices.size()) {
            return refuse_body("MESH.CUT.SUBMESH_RANGE", "submesh " + std::to_string(s) + " is not a whole-triangle range of the index list");
        }
        for (std::uint32_t t = sm.first_index / 3; t < (sm.first_index + sm.index_count) / 3; ++t) submesh_of[t] = s;
    }

    const BoxCutResult r = box_cut(body.positions, body.indices, cut.box, cut.caps);
    stats.replaced += r.replaced_count;
    stats.pieces += static_cast<std::uint32_t>(r.pieces.size());
    stats.caps += static_cast<std::uint32_t>(r.caps.size());
    stats.open_chains += r.open_chains;
    if (r.replaced_count == 0) return Result<model::MeshBody>(body);

    const auto corner = [&](std::size_t t, int k) { return body.indices[t * 3 + k]; };
    float facing = 1.0f;   // how the body's normals sit against its winding, read on a replaced triangle
    for (std::size_t t = 0; t < triangles && !body.normals.empty(); ++t) {
        if (!r.replaced[t]) continue;
        const Vec3 a = body.positions[corner(t, 0)], b = body.positions[corner(t, 1)], c = body.positions[corner(t, 2)];
        const Vec3 na = body.normals[corner(t, 0)], nb = body.normals[corner(t, 1)], nc = body.normals[corner(t, 2)];
        const float along = dot({na.x + nb.x + nc.x, na.y + nb.y + nc.y, na.z + nb.z + nc.z}, cross(sub(b, a), sub(c, a)));
        if (along == 0.0f) continue;
        facing = along > 0 ? 1.0f : -1.0f;
        break;
    }
    std::array<Vec3, 6> cap_normal{};
    for (const CutTriangle& cap : r.caps) {
        const CutVertex& v0 = r.vertices[cap.vertex[0]];
        const Vec3 w = cross(sub(r.vertices[cap.vertex[1]].position, v0.position), sub(r.vertices[cap.vertex[2]].position, v0.position));
        const Vec3 face = box_face_normal(cut.box, v0.cap_face);
        cap_normal[v0.cap_face] = scaled(face, dot(w, face) >= 0 ? facing : -facing);
    }

    model::MeshBody grown = body;
    const auto mix2 = [](Vec2 o, Vec2 v, float w) { return Vec2{o.x + v.x * w, o.y + v.y * w}; };
    const auto mix3 = [](Vec3 o, Vec3 v, float w) { return Vec3{o.x + v.x * w, o.y + v.y * w, o.z + v.z * w}; };
    const auto mix4 = [](Vec4 o, Vec4 v, float w) { return Vec4{o.x + v.x * w, o.y + v.y * w, o.z + v.z * w, o.w + v.w * w}; };
    for (const CutVertex& cv : r.vertices) {
        const bool cap = cv.cap_face >= 0;
        grown.positions.push_back(cv.position);
        const Vec3 n = cap ? cap_normal[cv.cap_face] : body.normals.empty() ? Vec3{} : unit(blend_of(body.normals, cv, mix3));
        if (!body.normals.empty()) grown.normals.push_back(n);
        if (!body.tangents.empty()) {
            const Vec4 blended = blend_of(body.tangents, cv, mix4);
            Vec3 t{blended.x, blended.y, blended.z};
            if (cap) {
                t = sub(t, scaled(n, dot(t, n)));
                if (dot(t, t) < 1e-8f) t = std::abs(n.x) < 0.9f ? cross(n, Vec3{1, 0, 0}) : cross(n, Vec3{0, 1, 0});
            }
            t = unit(t);
            grown.tangents.push_back({t.x, t.y, t.z, 1.0f});   // SR-MESH-TANGENT-W: .w is always +1
        }
        if (!body.uv0.empty()) grown.uv0.push_back(blend_of(body.uv0, cv, mix2));
        if (!body.uv1_lightmap.empty()) grown.uv1_lightmap.push_back(blend_of(body.uv1_lightmap, cv, mix2));
        if (!body.colors_rgba8.empty()) {
            std::array<float, 4> channel{};
            float total = 0.0f;
            for (int k = 0; k < 3; ++k) total += std::max(cv.weight[k], 0.0f);
            for (int k = 0; k < 3; ++k) {
                if (cv.weight[k] <= 0.0f) continue;
                const std::uint32_t c = body.colors_rgba8[cv.corner[k]];
                for (int b = 0; b < 4; ++b) channel[b] += static_cast<float>((c >> (8 * b)) & 0xFFu) * cv.weight[k] / total;
            }
            std::uint32_t packed = 0;
            for (int b = 0; b < 4; ++b) packed |= static_cast<std::uint32_t>(std::clamp(std::lround(channel[b]), 0L, 255L)) << (8 * b);
            grown.colors_rgba8.push_back(packed);
        }
    }

    std::vector<std::vector<std::uint32_t>> lists(body.submeshes.size() + 1);
    for (std::size_t t = 0; t < triangles; ++t) {
        if (!r.replaced[t]) lists[submesh_of[t]].insert(lists[submesh_of[t]].end(), {corner(t, 0), corner(t, 1), corner(t, 2)});
    }
    const auto base = static_cast<std::uint32_t>(vertex_count);
    for (const auto* made : {&r.pieces, &r.caps}) {
        for (const CutTriangle& tri : *made) {
            lists[submesh_of[tri.source]].insert(lists[submesh_of[tri.source]].end(), {base + tri.vertex[0], base + tri.vertex[1], base + tri.vertex[2]});
        }
    }

    // Vertices only the dropped triangles used are left out; the rest keep their order.
    std::vector<std::uint8_t> used(grown.positions.size(), 0);
    for (const std::vector<std::uint32_t>& list : lists) {
        for (const std::uint32_t v : list) used[v] = 1;
    }
    std::vector<std::uint32_t> remap(grown.positions.size(), UINT32_MAX);
    std::uint32_t kept = 0;
    for (std::size_t v = 0; v < used.size(); ++v) {
        if (used[v]) remap[v] = kept++;
    }
    const auto compact = [&](auto& values) {
        if (values.empty()) return;
        std::size_t to = 0;
        for (std::size_t v = 0; v < values.size(); ++v) {
            if (remap[v] != UINT32_MAX) values[to++] = values[v];
        }
        values.resize(to);
    };

    model::MeshBody out = std::move(grown);
    compact(out.positions);
    compact(out.normals);
    compact(out.tangents);
    compact(out.uv0);
    compact(out.uv1_lightmap);
    compact(out.colors_rgba8);
    out.indices.clear();
    out.submeshes.clear();
    for (std::size_t s = 0; s < lists.size(); ++s) {
        if (lists[s].empty()) continue;
        if (s < body.submeshes.size()) {
            out.submeshes.push_back({static_cast<std::uint32_t>(out.indices.size()), static_cast<std::uint32_t>(lists[s].size()), body.submeshes[s].material});
        }
        for (const std::uint32_t v : lists[s]) out.indices.push_back(remap[v]);
    }
    out.geometry_cut = true;
    return Result<model::MeshBody>(std::move(out));
}

}  // namespace echo::codecs
