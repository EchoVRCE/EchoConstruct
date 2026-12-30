#include "joined_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace echo::quest {
namespace {

using codecs::MeshCompType;
using codecs::MeshUsage;
using codecs::MeshVertexElement;

// Header table slots, in mesh_table_placements' order.
constexpr std::size_t kMeshes = 0, kDraws = 1, kVertexBuffers = 2, kIndexBuffers = 5, kMaterials = 10, kShaderSets = 11, kLodTiers = 12, kMeshBits = 14;
constexpr u32         kNoShaderSet = 0xFFFFFFFFu, kUnused = 0xFFFFFFFFu;
constexpr std::size_t kRowMaterial = 20;   // a shader row's last word: its material's place in the model's own list
constexpr std::size_t kHeaderMeshCount = 856, kHeaderLightMap = 864;
constexpr std::size_t kVertexFormatSlots = 36;
constexpr float       kAlwaysDrawn = 100000.0f;   // the single level every stock one-level model and import has
constexpr u64         kMeshBitsCapacity = 32;

// The bytes of a mesh row and of a draw row that say how it draws and have no field in MeshRow or MeshDraw.
constexpr std::pair<std::size_t, std::size_t> kMeshStateBytes[] = {{32, 52}, {104, 152}};
constexpr std::pair<std::size_t, std::size_t> kDrawStateBytes[] = {{0, 40}, {84, 112}};

std::vector<Diagnostic> refusal(std::string message) {
    return {{Severity::Blocking, "QUEST.MERGE.MODEL", std::move(message), {}, std::nullopt}};
}

template <typename T>
void put(std::vector<u8>& out, const T& value) {
    const auto* at = reinterpret_cast<const u8*>(&value);
    out.insert(out.end(), at, at + sizeof value);
}

u64 fnv1a64(std::span<const u8> bytes, u64 hash) {
    for (const u8 b : bytes) hash = (hash ^ b) * 0x100000001B3ull;
    return hash;
}

bool is_position(const MeshVertexElement& e) {
    return e.usage == static_cast<u8>(MeshUsage::Position) || e.usage == static_cast<u8>(MeshUsage::PrevPosition);
}
bool is_direction(const MeshVertexElement& e) {
    return e.usage == static_cast<u8>(MeshUsage::Normal) || e.usage == static_cast<u8>(MeshUsage::Tangent);
}

// The bounds law of an authored mesh row: box, and a sphere on its middle out to the farthest vertex.
void bound(codecs::MeshRow& row, std::span<const std::array<float, 3>> points) {
    std::array<float, 3> lo = points[0], hi = points[0];
    for (const auto& p : points)
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], p[k]);
            hi[k] = std::max(hi[k], p[k]);
        }
    for (int k = 0; k < 3; ++k) {
        row.aabb_min[k] = lo[k];
        row.aabb_max[k] = hi[k];
        row.sphere[k] = 0.5f * (lo[k] + hi[k]);
    }
    float radius2 = 0.0f;
    for (const auto& p : points) {
        const float x = p[0] - row.sphere[0], y = p[1] - row.sphere[1], z = p[2] - row.sphere[2];
        radius2 = std::max(radius2, x * x + y * y + z * z);
    }
    row.sphere[3] = std::sqrt(radius2);
}

// Rotates one direction and keeps it unit length; the fourth component (the bitangent's sign) is not touched. The game
// builds the bitangent from the world normal and tangent, so a mirrored placement needs no sign change.
void turn(u8* at, const std::array<double, 9>& m) {
    i16 packed[3];
    std::memcpy(packed, at, sizeof packed);
    std::array<double, 3> v{};
    for (int r = 0; r < 3; ++r) v[r] = m[r * 3] * packed[0] + m[r * 3 + 1] * packed[1] + m[r * 3 + 2] * packed[2];
    const double length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(length > 0.0)) return;
    for (int k = 0; k < 3; ++k) packed[k] = static_cast<i16>(std::lround(v[k] / length * 32767.0));
    std::memcpy(at, packed, sizeof packed);
}

// Gives a vertex a new normal and turns its tangent along with it. Either may be missing.
void set_normal(u8* normal_at, u8* tangent_at, const std::array<float, 3>& normal) {
    i16 packed[3];
    if (normal_at == nullptr) return;
    std::memcpy(packed, normal_at, sizeof packed);
    std::array<double, 3> was{double(packed[0]), double(packed[1]), double(packed[2])};
    const double          length = std::sqrt(was[0] * was[0] + was[1] * was[1] + was[2] * was[2]);
    for (int k = 0; k < 3; ++k) packed[k] = static_cast<i16>(std::lround(normal[k] * 32767.0));
    std::memcpy(normal_at, packed, sizeof packed);
    if (tangent_at == nullptr || !(length > 0.0)) return;
    std::memcpy(packed, tangent_at, sizeof packed);
    double along_new = 0, cosine = 0;
    for (int k = 0; k < 3; ++k) {
        was[k] /= length;
        along_new += packed[k] * normal[k];
        cosine += was[k] * normal[k];
    }
    if (cosine < -0.99) return;
    std::array<double, 3> turned;
    double                size = 0;
    for (int k = 0; k < 3; ++k) {
        turned[k] = packed[k] - along_new / (1.0 + cosine) * (was[k] + normal[k]);
        size += turned[k] * turned[k];
    }
    if (!(size > 0.0)) return;
    for (int k = 0; k < 3; ++k) packed[k] = static_cast<i16>(std::lround(turned[k] / std::sqrt(size) * 32767.0));
    std::memcpy(tangent_at, packed, sizeof packed);
}

u32 index_at(const std::vector<u8>& indices, u32 stride, std::size_t at) {
    u32 index = 0;
    std::memcpy(&index, indices.data() + at * stride, stride);
    return index;
}

struct RowBuilder {
    codecs::MeshVertexBuffer          format;
    std::vector<u32>                  streams;   // the streams that hold data, in the order they are packed
    std::array<std::vector<u8>, 4>    stream_bytes;
    std::vector<std::array<float, 3>> points;
    std::vector<u16>                  indices;

    explicit RowBuilder(const codecs::MeshVertexBuffer& like) : format(like) {
        for (u32 s = 0; s < 4; ++s)
            if (format.vertex_size(s) > 0) streams.push_back(s);
        std::ranges::stable_sort(streams, {}, [&](u32 s) { return format.stream_offset[s]; });
    }

    bool append(const JoinedPiece& piece) {
        const codecs::MeshResource&     res = piece.model->image.resource;
        const codecs::MeshRow&          mesh = res.meshes[piece.mesh_row];
        const codecs::MeshDraw&         draw = res.draws[piece.draw];
        const codecs::MeshVertexBuffer& vb = res.vertex_buffers[mesh.vertex_buffer];
        const std::vector<u8>&          vertices = piece.model->image.vertex_streams[mesh.vertex_buffer];
        const std::vector<u32>&         picked = piece.mesh->vertices;
        const std::size_t               base = points.size();
        if (base + picked.size() > 0xFFFF) return false;

        std::array<double, 9> normals{};
        if (piece.to_model != nullptr) {
            const Affine back = inverse(*piece.to_model);
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) normals[r * 3 + c] = back.linear[c * 3 + r];
        }
        std::array<std::size_t, 4> starts{};
        for (const u32 s : streams) {
            const std::size_t record = format.vertex_size(s);
            const u8*         from = vertices.data() + vb.stream_offset[s] + record * draw.first_vertex;
            starts[s] = stream_bytes[s].size();
            for (const u32 v : picked) stream_bytes[s].insert(stream_bytes[s].end(), from + record * v, from + record * (v + 1));
        }
        const auto place_of = [&](MeshUsage usage, std::size_t v) -> u8* {
            const MeshVertexElement* e = format.find(usage);
            return e == nullptr ? nullptr : stream_bytes[e->stream].data() + starts[e->stream] + v * format.vertex_size(e->stream) + e->offset;
        };
        for (std::size_t v = 0; v < piece.mesh->normals.size(); ++v)
            if (piece.mesh->normals[v] != std::array<float, 3>{}) set_normal(place_of(MeshUsage::Normal, v), place_of(MeshUsage::Tangent, v), piece.mesh->normals[v]);
        for (const u32 s : streams) {
            const std::size_t record = format.vertex_size(s);
            std::vector<u32> moved_offsets;   // a still model reads its previous position from the same bytes as its position
            for (const MeshVertexElement& e : format.elements) {
                if (e.stream != s || !(is_position(e) || is_direction(e)) || std::ranges::find(moved_offsets, e.offset) != moved_offsets.end()) continue;
                moved_offsets.push_back(e.offset);
                u8* at = stream_bytes[s].data() + starts[s] + e.offset;
                for (std::size_t v = 0; v < picked.size(); ++v, at += record) {
                    if (is_direction(e)) {
                        if (piece.to_model != nullptr) turn(at, e.usage == static_cast<u8>(MeshUsage::Normal) ? normals : piece.to_model->linear);
                        continue;
                    }
                    std::array<float, 3> p;
                    std::memcpy(p.data(), at, sizeof p);
                    if (piece.to_model != nullptr) {
                        const std::array<double, 3> moved = piece.to_model->point({p[0], p[1], p[2]});
                        p = {static_cast<float>(moved[0]), static_cast<float>(moved[1]), static_cast<float>(moved[2])};
                        std::memcpy(at, p.data(), sizeof p);
                    }
                    if (e.usage == static_cast<u8>(MeshUsage::Position)) points.push_back(p);
                }
            }
        }
        for (const u32 corner : piece.mesh->corners) indices.push_back(static_cast<u16>(base + corner));
        return true;
    }
};

}  // namespace

std::array<double, 3> Affine::point(const std::array<double, 3>& p) const {
    std::array<double, 3> out = offset;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) out[r] += linear[r * 3 + c] * p[c];
    return out;
}

double Affine::determinant() const {
    const auto& m = linear;
    return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
}

Affine affine_of(const Quat& q, const Vec3& position, const Vec3& scale) {
    const double length = std::sqrt(double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w);
    const double n = length > 0.0 ? 1.0 / length : 1.0;
    const double x = q.x * n, y = q.y * n, z = q.z * n, w = q.w * n;
    Affine out;
    out.linear = {(1 - 2 * (y * y + z * z)) * scale.x, 2 * (x * y - z * w) * scale.y,       2 * (x * z + y * w) * scale.z,
                  2 * (x * y + z * w) * scale.x,       (1 - 2 * (x * x + z * z)) * scale.y, 2 * (y * z - x * w) * scale.z,
                  2 * (x * z - y * w) * scale.x,       2 * (y * z + x * w) * scale.y,       (1 - 2 * (x * x + y * y)) * scale.z};
    out.offset = {position.x, position.y, position.z};
    return out;
}

Affine operator*(const Affine& outer, const Affine& inner) {
    Affine out;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) {
            double sum = 0;
            for (int k = 0; k < 3; ++k) sum += outer.linear[r * 3 + k] * inner.linear[k * 3 + c];
            out.linear[r * 3 + c] = sum;
        }
    out.offset = outer.point(inner.offset);
    return out;
}

Affine inverse(const Affine& a) {
    const auto&  m = a.linear;
    const double d = 1.0 / a.determinant();
    Affine       out;
    out.linear = {(m[4] * m[8] - m[5] * m[7]) * d, (m[2] * m[7] - m[1] * m[8]) * d, (m[1] * m[5] - m[2] * m[4]) * d,
                  (m[5] * m[6] - m[3] * m[8]) * d, (m[0] * m[8] - m[2] * m[6]) * d, (m[2] * m[3] - m[0] * m[5]) * d,
                  (m[3] * m[7] - m[4] * m[6]) * d, (m[1] * m[6] - m[0] * m[7]) * d, (m[0] * m[4] - m[1] * m[3]) * d};
    out.offset = {};
    const std::array<double, 3> back = out.point(a.offset);
    out.offset = {-back[0], -back[1], -back[2]};
    return out;
}

std::span<const u8> SourceModel::table_row(std::size_t slot, std::size_t row) const {
    return std::span(header).subspan(tables[slot].payload_offset + row * tables[slot].stride, tables[slot].stride);
}
std::span<const u8> SourceModel::shaderset_row(u32 row) const { return table_row(kShaderSets, row); }
std::size_t SourceModel::shaderset_count() const { return tables[kShaderSets].count; }

bool has_extra_shaders(const codecs::MeshDraw& draw) {
    return std::ranges::any_of(draw.shaderset_extra, [](u32 row) { return row != kNoShaderSet; });
}

static u32 shaderset_material(const SourceModel& model, u32 row) {
    u32 material = 0;
    std::memcpy(&material, model.shaderset_row(row).data() + kRowMaterial, sizeof material);
    return material;
}

Result<SourceModel> read_source_model(std::vector<u8> header, std::span<const u8> gpu) {
    Result<codecs::MeshImage> image = codecs::decode_mesh_image(header, gpu);
    if (!image.ok()) return std::vector<Diagnostic>(image.diagnostics().begin(), image.diagnostics().end());
    Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header);
    if (!facts.ok()) return std::vector<Diagnostic>(facts.diagnostics().begin(), facts.diagnostics().end());
    if (facts.value().dynamic_instanced || facts.value().lightmap != codecs::kModelNoLightMap) return refusal("the model is not plain level geometry");
    SourceModel out{std::move(image.value()), std::move(codecs::mesh_table_placements(header).value()), std::move(header)};
    const auto  carried = {kMeshes, kDraws, kVertexBuffers, kIndexBuffers, kMaterials, kShaderSets, kLodTiers, kMeshBits};
    for (std::size_t slot = 0; slot < out.tables.size(); ++slot)
        if (out.tables[slot].count != 0 && std::ranges::find(carried, slot) == carried.end())
            return refusal("the model holds a table a joined model cannot carry");
    const codecs::MeshResource& res = out.image.resource;
    for (const codecs::MeshRow& m : res.meshes)
        if (m.vertex_buffer >= res.vertex_buffers.size() || m.index_buffer >= res.index_buffers.size() || std::size_t{m.draw_first} + m.draw_count > res.draws.size())
            return refusal("a mesh row names a buffer or a draw the model does not hold");
    for (u32 row = 0; row < out.shaderset_count(); ++row)
        if (shaderset_material(out, row) >= res.material_names.size()) return refusal("a shader row names a material the model does not hold");
    return out;
}

std::vector<u8> draw_state(const SourceModel& model, u32 mesh_row, u32 draw_index) {
    const codecs::MeshResource&     res = model.image.resource;
    const codecs::MeshRow&          mesh = res.meshes[mesh_row];
    const codecs::MeshDraw&         draw = res.draws[draw_index];
    const codecs::MeshVertexBuffer& vb = res.vertex_buffers[mesh.vertex_buffer];
    const codecs::MeshIndexBuffer&  ib = res.index_buffers[mesh.index_buffer];
    if (draw.vertex_count == 0 || draw.index_count == 0 || draw.index_count % 3 != 0 || (ib.index_stride != 2 && ib.index_stride != 4)) return {};
    if (u64{draw.first_vertex} + draw.vertex_count > vb.vertex_count || u64{draw.first_index} + draw.index_count > ib.index_count) return {};

    std::vector<u8> out;
    bool            position = false;
    for (const MeshVertexElement& e : vb.elements) {
        if (e.stream >= 4 || e.step != 0) return {};
        if (is_position(e) && (e.type != static_cast<u8>(MeshCompType::Float32) || e.components != 3)) return {};
        if (is_direction(e) && (e.type != static_cast<u8>(MeshCompType::Snorm16) || e.components < 3)) return {};
        position |= e.usage == static_cast<u8>(MeshUsage::Position);
        put(out, e);
    }
    if (!position) return {};
    for (u32 s = 0; s < 4; ++s)
        if (vb.vertex_size(s) > 0 && vb.stream_vertices[s] != vb.vertex_count) return {};
    put(out, mesh.flags);
    put(out, draw.prim_type);
    const std::span<const u8> mesh_bytes = model.table_row(kMeshes, mesh_row), draw_bytes = model.table_row(kDraws, draw_index);
    for (const auto& [from, to] : kMeshStateBytes) out.insert(out.end(), mesh_bytes.begin() + from, mesh_bytes.begin() + to);
    for (const auto& [from, to] : kDrawStateBytes) out.insert(out.end(), draw_bytes.begin() + from, draw_bytes.begin() + to);
    put(out, res.material_names[draw.material_index]);
    // Only the row's material counts: the game takes a static model's shader from the level's own table.
    put(out, res.material_names[shaderset_material(model, draw.shaderset_index)]);
    return out;
}

DrawMesh used_mesh(const SourceModel& model, u32 mesh_row, u32 draw_index) {
    const codecs::MeshResource& res = model.image.resource;
    const codecs::MeshDraw&     draw = res.draws[draw_index];
    const u32                   buffer = res.meshes[mesh_row].index_buffer, stride = res.index_buffers[buffer].index_stride;
    std::vector<u32>            place(draw.vertex_count, kUnused);
    DrawMesh                    out;
    for (u32 i = 0; i < draw.index_count; ++i) {
        const u32 index = index_at(model.image.index_streams[buffer], stride, std::size_t{draw.first_index} + i);
        if (index < draw.first_vertex || index - draw.first_vertex >= draw.vertex_count) return {};
        place[index - draw.first_vertex] = 0;
        out.corners.push_back(index - draw.first_vertex);
    }
    for (u32 v = 0; v < draw.vertex_count; ++v) {
        if (place[v] == kUnused) continue;
        place[v] = static_cast<u32>(out.vertices.size());
        out.vertices.push_back(v);
    }
    for (u32& corner : out.corners) corner = place[corner];
    return out;
}

Result<JoinedModel> join_model(std::span<const std::vector<JoinedPiece>> rows) {
    codecs::MeshImage                image;
    codecs::MeshResource&            res = image.resource;
    std::vector<u8>                  shadersets;
    std::vector<std::pair<u32, u32>> shaderset_source;
    std::vector<std::array<u64, 3>> hashes;
    const auto material_index = [&](u64 name) {
        const auto it = std::ranges::find(res.material_names, name);
        if (it != res.material_names.end()) return static_cast<u32>(it - res.material_names.begin());
        res.material_names.push_back(name);
        return static_cast<u32>(res.material_names.size() - 1);
    };
    const auto place = [&](std::size_t bytes) {
        const u64 at = (image.gpu_size + 15) & ~u64{15};
        image.gpu_size = at + bytes;
        return static_cast<u32>(at);
    };

    const auto add_shaderset = [&](u32 joined_row, u32 source_row) {
        const SourceModel&        from = *rows[joined_row].front().model;
        const std::span<const u8> bytes = from.shaderset_row(source_row);
        shadersets.insert(shadersets.end(), bytes.begin(), bytes.begin() + kRowMaterial);
        put(shadersets, material_index(from.image.resource.material_names[shaderset_material(from, source_row)]));
        shaderset_source.emplace_back(joined_row, source_row);
        return static_cast<u32>(shaderset_source.size() - 1);
    };
    // Stock draws find their extra shaders at a few fixed places, so a model that has any brings its whole table, first.
    const SourceModel* whole_table = nullptr;
    for (u32 r = 0; r < rows.size() && whole_table == nullptr; ++r) {
        const JoinedPiece& piece = rows[r].front();
        if (!has_extra_shaders(piece.model->image.resource.draws[piece.draw])) continue;
        whole_table = piece.model;
        for (u32 s = 0; s < whole_table->shaderset_count(); ++s) add_shaderset(r, s);
    }

    for (const std::vector<JoinedPiece>& pieces : rows) {
        const JoinedPiece&          first = pieces.front();
        const codecs::MeshResource& like = first.model->image.resource;
        codecs::MeshRow             mesh = like.meshes[first.mesh_row];
        codecs::MeshDraw            draw = like.draws[first.draw];
        RowBuilder                  row(like.vertex_buffers[mesh.vertex_buffer]);
        for (const JoinedPiece& piece : pieces)
            if (!row.append(piece)) return refusal("the joined mesh does not fit 16-bit indices");
        if (row.points.empty()) return refusal("the joined mesh has no vertices");

        const auto vertex_count = static_cast<u32>(row.points.size());
        std::vector<u8> vertices, indices(row.indices.size() * sizeof(u16));
        for (u32 s = 0; s < 4; ++s) row.format.stream_offset[s] = row.format.stream_vertices[s] = 0;
        for (const u32 s : row.streams) {
            row.format.stream_offset[s] = static_cast<u32>(vertices.size());
            row.format.stream_vertices[s] = vertex_count;
            vertices.insert(vertices.end(), row.stream_bytes[s].begin(), row.stream_bytes[s].end());
        }
        std::memcpy(indices.data(), row.indices.data(), indices.size());
        row.format.vertex_count = vertex_count;
        row.format.gpu_offset = place(vertices.size());
        const u32 index_count = static_cast<u32>(row.indices.size());
        const u32 index_at = place(indices.size());

        draw.material_index = material_index(like.material_names[draw.material_index]);
        if (first.model != whole_table) {
            if (has_extra_shaders(draw)) return refusal("two models with extra shaders do not fit one");
            draw.shaderset_index = add_shaderset(static_cast<u32>(res.meshes.size()), draw.shaderset_index);
        }
        draw.first_vertex = draw.first_index = 0;
        draw.vertex_count = vertex_count;
        draw.index_count = index_count;
        mesh.vertex_buffer = mesh.index_buffer = mesh.draw_first = static_cast<u32>(res.meshes.size());
        mesh.draw_count = 1;
        bound(mesh, row.points);

        std::array<u64, 3>& hash = hashes.emplace_back();
        u64 seed = 0xCBF29CE484222325ull;
        for (u64& word : hash) word = seed = fnv1a64(indices, fnv1a64(vertices, seed));
        res.meshes.push_back(mesh);
        res.draws.push_back(draw);
        res.vertex_buffers.push_back(std::move(row.format));
        res.index_buffers.push_back({index_at, index_count, 2, 0});
        image.vertex_streams.push_back(std::move(vertices));
        image.index_streams.push_back(std::move(indices));
    }
    res.lod_tiers.push_back({0, static_cast<u32>(res.meshes.size()), 0.0f, 0.0f, kAlwaysDrawn, kAlwaysDrawn});

    const SourceModel&                              like = *rows.front().front().model;
    const std::size_t                               bit_words = (res.meshes.size() + 63) / 64;
    const std::pair<std::size_t, std::size_t>       counts[] = {{kMeshes, res.meshes.size()}, {kDraws, res.draws.size()},
        {kVertexBuffers, res.vertex_buffers.size()}, {kIndexBuffers, res.index_buffers.size()}, {kMaterials, res.material_names.size()},
        {kShaderSets, shadersets.size() / like.tables[kShaderSets].stride}, {kLodTiers, res.lod_tiers.size()}, {kMeshBits, bit_words}};
    image.tables = like.image.tables;
    for (codecs::MeshTableMeta& meta : image.tables) meta.count = meta.capacity = meta.size = meta.alignment = 0;
    for (const auto& [slot, count] : counts) {
        codecs::MeshTableMeta& meta = image.tables[slot];
        meta.count = count;
        meta.capacity = slot == kMeshBits ? std::max<u64>(count, kMeshBitsCapacity) : count;
        meta.size = meta.capacity * like.tables[slot].stride;
    }
    image.raw_tables.assign(image.tables.size(), {});
    image.raw_tables[kShaderSets] = std::move(shadersets);
    image.raw_tables[kMeshBits].assign(bit_words * like.tables[kMeshBits].stride, 0);

    // Where the tables land is the encoder's business: write once to learn it, then again with the carried words.
    Result<codecs::MeshBlobPair> draft = codecs::author_mesh_resource(image);
    if (!draft.ok()) return std::vector<Diagnostic>(draft.diagnostics().begin(), draft.diagnostics().end());
    const std::vector<codecs::MeshTablePlacement> placed = codecs::mesh_table_placements(draft.value().header).value();
    std::vector<u8> carried(draft.value().header.size(), 0);
    const auto carry = [&](std::size_t at, std::span<const u8> bytes) { std::ranges::copy(bytes, carried.begin() + static_cast<std::ptrdiff_t>(at)); };
    const auto carry_word = [&](std::size_t at, u64 word) { std::memcpy(carried.data() + at, &word, sizeof word); };
    carry_word(kHeaderMeshCount, res.meshes.size());
    carry_word(kHeaderLightMap, codecs::kModelNoLightMap);
    for (std::size_t r = 0; r < rows.size(); ++r) {
        const JoinedPiece& first = rows[r].front();
        const std::size_t  mesh_at = placed[kMeshes].payload_offset + r * placed[kMeshes].stride;
        const std::size_t  draw_at = placed[kDraws].payload_offset + r * placed[kDraws].stride;
        const std::size_t  format_at = placed[kVertexBuffers].payload_offset + r * placed[kVertexBuffers].stride;
        for (std::size_t w = 0; w < 3; ++w) carry_word(mesh_at + 8 * w, hashes[r][w]);
        for (const auto& [from, to] : kMeshStateBytes) carry(mesh_at + from, first.model->table_row(kMeshes, first.mesh_row).subspan(from, to - from));
        for (const auto& [from, to] : kDrawStateBytes) carry(draw_at + from, first.model->table_row(kDraws, first.draw).subspan(from, to - from));
        for (std::size_t e = res.vertex_buffers[r].elements.size(); e < kVertexFormatSlots; ++e) carry_word(format_at + 8 * e, codecs::kVertexFormatFiller);
    }
    for (std::size_t at = 0; at < carried.size(); ++at)
        if (carried[at] != 0) image.header_residue.emplace_back(static_cast<u32>(at), carried[at]);
    Result<codecs::MeshBlobPair> written = codecs::author_mesh_resource(image);
    if (!written.ok()) return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
    return JoinedModel{std::move(written.value()), std::move(shaderset_source)};
}

}  // namespace echo::quest
