#include <echo/codecs/mesh_surgery.hpp>

#include <echo/codecs/mesh_cut.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>

#include <meshoptimizer.h>

namespace echo::codecs {
namespace {

constexpr std::size_t kSlotMeshes = 0;
constexpr std::size_t kSlotDraws = 1;
constexpr std::size_t kSlotVertexBuffers = 2;
constexpr std::size_t kSlotIndexBuffers = 5;
constexpr std::size_t kSlotShaderSets = 11;
constexpr std::size_t kSlotLodTiers = 12;
constexpr std::size_t kShaderSetRowBytes = 24;   // SGMeshShaderSet: shaderset +0, material symbol +8, index +16, material +20
constexpr std::size_t kSlotMeshBits = 14;
constexpr std::string_view kSlotNames[] = {"meshes", "renderparams", "vertexbuffers", "morphvertexbuffers",
                                           "morphindexbuffers", "indexbuffers", "lodchildindices", "cbufferindices",
                                           "vertexfacebuffers", "nortanshared", "materialnames", "meshshadersets",
                                           "lodtiers", "texoverrides", "u64table"};
constexpr std::size_t kSlotCount = std::size(kSlotNames);

constexpr std::size_t kFixedHeaderBytes = 888;   // descriptors and trailer words; table payloads follow
constexpr std::size_t kMeshRowCountOffset = 856;
constexpr std::size_t kLightMapOffset = 864;
constexpr std::size_t kMeshHashWords[] = {0, 8, 16};   // content hashes, as mesh_image_from_body writes them
constexpr std::uint64_t kMeshBitsCapacity = 32;        // mesh_image_from_body's capacity floor for +800
constexpr std::uint32_t kEmptyTierFirstRow = 0xFFFF;
constexpr std::size_t kMaxBufferAlignment = 4096;
constexpr std::uint32_t kNone = ~std::uint32_t{0};
constexpr std::uint32_t kRgbMask = 0x00FFFFFFu;

template <class T = DerivedModel>
Result<T> refuse(std::string code, std::string message, std::string subject = "CGInstancedModelResourceWin10") {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

Result<DerivedModel> forward(std::span<const Diagnostic> diags) {
    return Result<DerivedModel>(std::vector<Diagnostic>(diags.begin(), diags.end()));
}

std::size_t align_up(std::size_t cursor, std::size_t alignment) noexcept {
    if (alignment <= 1) return cursor;
    const std::size_t rem = cursor % alignment;
    return rem == 0 ? cursor : cursor + (alignment - rem);
}

// A relaid buffer keeps the power-of-two alignment its root offset had, so an unchanged layout
// reproduces the root's offsets exactly and a changed one never aligns worse than stock did.
std::size_t alignment_of(std::size_t root_offset) noexcept {
    if (root_offset == 0) return 1;
    return std::min(root_offset & (~root_offset + 1), kMaxBufferAlignment);
}

std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes, std::uint64_t seed) noexcept {
    std::uint64_t h = seed;
    for (const std::uint8_t b : bytes) {
        h ^= b;
        h *= 0x100000001B3ull;
    }
    return h;
}

std::uint32_t read_index(const std::uint8_t* p, std::uint32_t stride) noexcept {
    if (stride == 2) {
        std::uint16_t v = 0;
        std::memcpy(&v, p, 2);
        return v;
    }
    std::uint32_t v = 0;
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

// Copies the records of source vertices [first, first + count) to `dst`. The lever reads each
// record `shift` records away (wrapping), so a broken copy is something a test can provoke.
void copy_records(std::uint8_t* dst, const std::uint8_t* src, std::uint32_t first, std::uint32_t count,
                  std::uint32_t vertices, std::uint32_t record, std::int64_t shift) noexcept {
    if (shift == 0) {
        std::memcpy(dst, src + std::size_t{first} * record, std::size_t{count} * record);
        return;
    }
    const auto n = static_cast<std::int64_t>(vertices);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::int64_t from = ((static_cast<std::int64_t>(first) + i + shift) % n + n) % n;
        std::memcpy(dst + std::size_t{i} * record, src + static_cast<std::size_t>(from) * record, record);
    }
}

struct RowOut {
    MeshRow                    row;
    MeshVertexBuffer           vertex_buffer;
    MeshIndexBuffer            index_buffer;
    std::vector<std::uint8_t>  vertices;
    std::vector<std::uint8_t>  indices;
    std::vector<VertexSource>  sources;
    bool                       content_changed{};
    std::array<std::uint64_t, 3> hashes{};
};

// An output mesh row and the root row it was made from: its header residue, and its buffers'
// alignment, follow that row. A regenerated coarse row is made from a near row.
struct RowPlan {
    RowOut*                    content{};
    std::uint32_t              source_row{};
    bool                       regenerated{};
    std::vector<MeshDraw>      draws;
    std::vector<std::uint32_t> draw_sources;
    std::uint32_t              vertex_buffer{};
    std::uint32_t              index_buffer{};
};

constexpr float kLodTargetError = 0.02f;     // metres, absolute (D6)
constexpr double kLodKeptFullRatio = 0.9;    // a simplification keeping more than this is not worth a row
constexpr float kBandErrorPerMetre = 0.002f;  // a level the user set may be off by about two headset pixels where it starts
constexpr float kBandErrorOfRadius = 0.1f;    // and never by more than this share of its row's size

// The authored bounds law: AABB, sphere centred on its midpoint, radius to the farthest vertex.
void bound_row(MeshRow& row, const std::uint8_t* at, std::size_t step, std::uint32_t count) {
    float lo[3]{};
    float hi[3]{};
    std::memcpy(lo, at, 12);
    std::memcpy(hi, at, 12);
    for (std::uint32_t v = 1; v < count; ++v) {
        float p[3];
        std::memcpy(p, at + std::size_t{v} * step, 12);
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], p[k]);
            hi[k] = std::max(hi[k], p[k]);
        }
    }
    float radius2 = 0.0f;
    for (int k = 0; k < 3; ++k) {
        row.aabb_min[k] = lo[k];
        row.aabb_max[k] = hi[k];
        row.sphere[k] = 0.5f * (lo[k] + hi[k]);
    }
    for (std::uint32_t v = 0; v < count; ++v) {
        float p[3];
        std::memcpy(p, at + std::size_t{v} * step, 12);
        const float dx = p[0] - row.sphere[0], dy = p[1] - row.sphere[1], dz = p[2] - row.sphere[2];
        radius2 = std::max(radius2, dx * dx + dy * dy + dz * dz);
    }
    row.sphere[3] = std::sqrt(radius2);
}

void hash_row(RowOut& o) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::uint64_t& word : o.hashes) {
        h = fnv1a64(o.indices, fnv1a64(o.vertices, h));
        word = h;
    }
}

const MeshVertexElement* float3_position(const MeshVertexBuffer& vb) {
    const MeshVertexElement* position = vb.find(MeshUsage::Position, 0);
    if (position == nullptr || position->type != static_cast<std::uint8_t>(MeshCompType::Float32) || position->components < 3
        || position->stream >= 4 || vb.vertex_size(position->stream) == 0 || vb.stream_vertices[position->stream] == 0) {
        return nullptr;
    }
    return position;
}

}  // namespace

// Ericson, Real-Time Collision Detection 5.1.5.
double point_triangle_distance2(const float* p, const float* a, const float* b, const float* c) {
    using V = std::array<double, 3>;
    auto sub = [](const float* u, const float* v) { return V{double(u[0]) - v[0], double(u[1]) - v[1], double(u[2]) - v[2]}; };
    auto dot = [](const V& u, const V& v) { return u[0] * v[0] + u[1] * v[1] + u[2] * v[2]; };
    const V ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
    auto at = [&](double v, double w) {
        const double dx = p[0] - (a[0] + v * ab[0] + w * ac[0]);
        const double dy = p[1] - (a[1] + v * ab[1] + w * ac[1]);
        const double dz = p[2] - (a[2] + v * ab[2] + w * ac[2]);
        return dx * dx + dy * dy + dz * dz;
    };
    const double d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return at(0, 0);
    const V bp = sub(p, b);
    const double d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return at(1, 0);
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return at(d1 / (d1 - d3), 0);
    const V cp = sub(p, c);
    const double d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return at(0, 1);
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return at(0, d2 / (d2 - d6));
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        const double w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return at(1 - w, w);
    }
    const double denom = 1.0 / (va + vb + vc);
    return at(vb * denom, vc * denom);
}

namespace {

struct GridScratch {
    std::vector<std::uint8_t>  state;        // per vertex: 0 unseen, 1 on the output, 2 checked
    std::vector<std::uint32_t> cell_start;
    std::vector<std::uint32_t> cell_fill;
    std::vector<std::uint32_t> cell_items;   // output triangle numbers, grouped by cell
    std::vector<std::array<int, 6>> spans;   // per output triangle, its cell box
};

// Locks every vertex of `input` that lies farther than `tolerance` from the triangles of
// `output`, and returns how many it locked. Each output triangle is entered in every cell of a
// uniform grid that its error-grown box touches, so a vertex only meets the triangles of its cell.
std::size_t lock_far_vertices(const float* positions, std::size_t vertex_count, std::span<const std::uint32_t> input,
                              std::span<const std::uint32_t> output, float tolerance, std::vector<std::uint8_t>& lock, GridScratch& g) {
    const float err = tolerance;
    const double err2 = double(err) * err;
    g.state.assign(vertex_count, 0);
    for (const std::uint32_t v : output) g.state[v] = 1;
    const std::size_t triangles = output.size() / 3;
    std::size_t locked = 0;
    if (triangles == 0) {
        for (const std::uint32_t v : input) {
            if (lock[v] & meshopt_SimplifyVertex_Lock) continue;
            lock[v] |= meshopt_SimplifyVertex_Lock;
            ++locked;
        }
        return locked;
    }

    float lo[3] = {positions[output[0] * 3], positions[output[0] * 3 + 1], positions[output[0] * 3 + 2]};
    float hi[3] = {lo[0], lo[1], lo[2]};
    for (const std::uint32_t v : output) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], positions[std::size_t{v} * 3 + k]);
            hi[k] = std::max(hi[k], positions[std::size_t{v} * 3 + k]);
        }
    }
    double diagonal2 = 0.0;
    for (int k = 0; k < 3; ++k) {
        lo[k] -= err;
        hi[k] += err;
        diagonal2 += double(hi[k] - lo[k]) * (hi[k] - lo[k]);
    }
    const double cell = std::max(2.0 * err, std::sqrt(diagonal2) / std::cbrt(double(triangles)));
    int dims[3];
    double scale[3];
    for (int k = 0; k < 3; ++k) {
        dims[k] = std::clamp(static_cast<int>((hi[k] - lo[k]) / cell) + 1, 1, 64);
        scale[k] = dims[k] / double(hi[k] - lo[k]);
    }
    auto cell_of = [&](double x, int k) { return std::clamp(static_cast<int>((x - lo[k]) * scale[k]), 0, dims[k] - 1); };
    auto cell_index = [&](int x, int y, int z) { return (std::size_t(z) * dims[1] + y) * dims[0] + x; };

    g.cell_start.assign(std::size_t(dims[0]) * dims[1] * dims[2] + 1, 0);
    g.spans.resize(triangles);
    for (std::size_t t = 0; t < triangles; ++t) {
        std::array<int, 6>& span = g.spans[t];
        for (int k = 0; k < 3; ++k) {
            float a = positions[std::size_t{output[3 * t]} * 3 + k], b = a;
            for (int j = 1; j < 3; ++j) {
                a = std::min(a, positions[std::size_t{output[3 * t + j]} * 3 + k]);
                b = std::max(b, positions[std::size_t{output[3 * t + j]} * 3 + k]);
            }
            span[k] = cell_of(double(a) - err, k);
            span[k + 3] = cell_of(double(b) + err, k);
        }
        for (int z = span[2]; z <= span[5]; ++z)
            for (int y = span[1]; y <= span[4]; ++y)
                for (int x = span[0]; x <= span[3]; ++x) ++g.cell_start[cell_index(x, y, z) + 1];
    }
    for (std::size_t i = 1; i < g.cell_start.size(); ++i) g.cell_start[i] += g.cell_start[i - 1];
    g.cell_fill.assign(g.cell_start.begin(), g.cell_start.end() - 1);
    g.cell_items.resize(g.cell_start.back());
    for (std::size_t t = 0; t < triangles; ++t) {
        const std::array<int, 6>& span = g.spans[t];
        for (int z = span[2]; z <= span[5]; ++z)
            for (int y = span[1]; y <= span[4]; ++y)
                for (int x = span[0]; x <= span[3]; ++x) g.cell_items[g.cell_fill[cell_index(x, y, z)]++] = static_cast<std::uint32_t>(t);
    }

    for (const std::uint32_t v : input) {
        if (g.state[v] != 0) continue;
        g.state[v] = 2;
        const float* p = positions + std::size_t{v} * 3;
        const std::size_t c = cell_index(cell_of(p[0], 0), cell_of(p[1], 1), cell_of(p[2], 2));
        bool close = false;
        for (std::uint32_t i = g.cell_start[c]; i < g.cell_start[c + 1] && !close; ++i) {
            const std::uint32_t* tri = output.data() + std::size_t{g.cell_items[i]} * 3;
            close = point_triangle_distance2(p, positions + std::size_t{tri[0]} * 3, positions + std::size_t{tri[1]} * 3,
                                             positions + std::size_t{tri[2]} * 3) <= err2;
        }
        if (!close) {
            lock[v] |= meshopt_SimplifyVertex_Lock;
            ++locked;
        }
    }
    return locked;
}

struct LodScratch {
    std::vector<float>         positions;     // the near row's, xyz per vertex
    std::vector<std::uint32_t> window;        // one draw's indices, relative to its lowest vertex
    std::vector<std::uint32_t> simplified;
    std::vector<std::uint8_t>  lock;          // meshopt vertex flags over the draw's window
    GridScratch                grid;
    std::vector<std::uint32_t> row_indices;   // the tier row's triangles, in near-row vertex numbers
    std::vector<std::uint32_t> draw_ends;     // per near draw, the end of its run in row_indices
    std::vector<std::uint8_t>  used;
    std::vector<std::uint32_t> prefix;
};

// What else a simplification keeps besides positions: per vertex a normal, a texture UV, a lightmap UV and two paints.
constexpr std::size_t kSteerFloats = 15, kSteerPaint = 7;
using SteerValues = std::vector<float>;
using SteerWeights = std::array<float, kSteerFloats>;

void set_steer(SteerValues& values, std::size_t at, std::span<const float> from) {
    for (std::size_t k = 0; k < from.size(); ++k) values[at + k] = std::isfinite(from[k]) ? from[k] : 0.0f;
}

// Weights in meshopt's unit, the mesh's largest extent: a normal turned by 60 degrees costs `tolerance`, and a UV that
// slides costs the distance its texture moves over the surface. A quarter of a paint channel's range costs `tolerance` too.
SteerWeights steer_weights(const float* positions, const float* steer, std::size_t vertex_count, std::span<const std::uint32_t> triangles,
                           float tolerance) {
    std::array<float, 3> lo{positions[0], positions[1], positions[2]}, hi = lo;
    for (std::size_t v = 0; v < vertex_count; ++v) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], positions[v * 3 + k]);
            hi[k] = std::max(hi[k], positions[v * 3 + k]);
        }
    }
    const float extent = std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]});
    if (!(extent > 0.0f)) return {};
    double world = 0.0;
    std::array<double, 2> uv{};
    for (std::size_t t = 0; t + 2 < triangles.size(); t += 3) {
        const std::uint32_t a = triangles[t], b = triangles[t + 1], c = triangles[t + 2];
        double ab[3], ac[3];
        for (int k = 0; k < 3; ++k) {
            ab[k] = double(positions[b * 3 + k]) - positions[a * 3 + k];
            ac[k] = double(positions[c * 3 + k]) - positions[a * 3 + k];
        }
        world += std::hypot(ab[1] * ac[2] - ab[2] * ac[1], ab[2] * ac[0] - ab[0] * ac[2], ab[0] * ac[1] - ab[1] * ac[0]);
        for (std::size_t set = 0; set < 2; ++set) {
            const auto at = [&](std::uint32_t v, std::size_t k) { return double(steer[v * kSteerFloats + 3 + set * 2 + k]); };
            uv[set] += std::abs((at(b, 0) - at(a, 0)) * (at(c, 1) - at(a, 1)) - (at(b, 1) - at(a, 1)) * (at(c, 0) - at(a, 0)));
        }
    }
    SteerWeights weights{};
    for (std::size_t k = 0; k < 3; ++k) weights[k] = tolerance / extent;
    for (std::size_t set = 0; set < 2; ++set) {
        const auto weight = uv[set] > 0.0 ? static_cast<float>(std::sqrt(world / uv[set]) / extent) : 0.0f;
        weights[3 + set * 2] = weights[4 + set * 2] = weight;
    }
    for (std::size_t k = kSteerPaint; k < kSteerFloats; ++k)
        for (std::size_t v = 1; v < vertex_count && weights[k] == 0.0f; ++v)
            if (steer[v * kSteerFloats + k] != steer[k]) weights[k] = 4.0f * tolerance / extent;
    return weights;
}

// How far a level that starts `from_m` away may stray from the near one.
float band_tolerance(float from_m, float radius) {
    return std::max(std::min(from_m * kBandErrorPerMetre, radius * kBandErrorOfRadius), 0.0005f);
}

// meshopt bounds a collapse by its quadric (distance to the removed vertex's planes), which a thin
// spike passes while its tip moves far, so each draw is measured, and vertices past the bound are
// locked and the draw simplified again. A draw that does not settle keeps full detail.
constexpr int kLodGuardPasses = 4;
constexpr int kBandGuardPasses = 12;   // a level the user asked for is worth the passes a dense model needs

struct SimplifyRules {
    float    tolerance{kLodTargetError};
    unsigned options{};
    bool     guarded{true};
};

// `steer` holds kSteerFloats per vertex, or is null to follow positions alone.
std::size_t simplify_draw(LodScratch& s, const float* positions, const float* steer, std::size_t vertex_count, std::size_t target,
                          const SimplifyRules& rules) {
    const std::size_t count = s.window.size();
    const SteerWeights weights = steer != nullptr ? steer_weights(positions, steer, vertex_count, s.window, rules.tolerance) : SteerWeights{};
    const auto locked_pass = [&](const std::uint8_t* lock) {
        return meshopt_simplifyWithAttributes(s.simplified.data(), s.window.data(), count, positions, vertex_count, 3 * sizeof(float), steer,
                                              steer != nullptr ? kSteerFloats * sizeof(float) : 0, steer != nullptr ? weights.data() : nullptr,
                                              steer != nullptr ? kSteerFloats : 0, lock, target, rules.tolerance, rules.options, nullptr);
    };
    std::size_t kept = steer != nullptr ? locked_pass(nullptr)
                                        : meshopt_simplify(s.simplified.data(), s.window.data(), count, positions, vertex_count, 3 * sizeof(float),
                                                           target, rules.tolerance, rules.options, nullptr);
    if (!rules.guarded) return kept;
    s.lock.assign(vertex_count, 0);
    for (int pass = 0;; ++pass) {
        const std::size_t far = lock_far_vertices(positions, vertex_count, s.window, std::span(s.simplified.data(), kept), rules.tolerance, s.lock, s.grid);
        if (far == 0) return kept;
        if (pass == (steer != nullptr ? kBandGuardPasses : kLodGuardPasses)) break;
        kept = locked_pass(s.lock.data());
    }
    std::copy(s.window.begin(), s.window.end(), s.simplified.begin());
    return count;
}

// One coarse-tier row made from a cut near row: each draw simplified with its border locked, and
// the near records the result still uses copied in their order. Returns false when nothing is left.
bool regenerate_row(const RowOut& near, std::span<const MeshDraw> near_draws,
                    std::span<const std::uint32_t> near_draw_sources, double ratio, const SimplifyRules& rules, const SteerValues* steer, LodScratch& s,
                    RowOut& out, RowPlan& plan, bool& kept_full) {
    const std::uint32_t stride = near.index_buffer.index_stride;
    const std::uint32_t vertices = near.vertex_buffer.vertex_count;
    auto near_index = [&](std::size_t i) { return read_index(near.indices.data() + i * stride, stride); };

    std::size_t input_indices = 0;
    s.row_indices.clear();
    s.draw_ends.clear();
    for (const MeshDraw& draw : near_draws) {
        input_indices += draw.index_count;
        if (draw.index_count > 0) {
            s.window.resize(draw.index_count);
            std::uint32_t lo = kNone, hi = 0;
            for (std::uint32_t k = 0; k < draw.index_count; ++k) {
                const std::uint32_t v = near_index(std::size_t{draw.first_index} + k);
                s.window[k] = v;
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
            for (std::uint32_t& v : s.window) v -= lo;
            const auto target = static_cast<std::size_t>(std::llround(draw.index_count / 3 * ratio)) * 3;
            s.simplified.resize(draw.index_count);
            const std::size_t kept = simplify_draw(s, s.positions.data() + std::size_t{lo} * 3, steer != nullptr ? steer->data() + lo * kSteerFloats : nullptr,
                                                   std::size_t{hi} - lo + 1, target, rules);
            for (std::size_t k = 0; k < kept; ++k) s.row_indices.push_back(s.simplified[k] + lo);
        }
        s.draw_ends.push_back(static_cast<std::uint32_t>(s.row_indices.size()));
    }
    kept_full = static_cast<double>(s.row_indices.size()) > kLodKeptFullRatio * static_cast<double>(input_indices);
    if (kept_full) {
        s.row_indices.clear();
        s.draw_ends.clear();
        for (const MeshDraw& draw : near_draws) {
            for (std::uint32_t k = 0; k < draw.index_count; ++k) s.row_indices.push_back(near_index(std::size_t{draw.first_index} + k));
            s.draw_ends.push_back(static_cast<std::uint32_t>(s.row_indices.size()));
        }
    }
    if (s.row_indices.empty()) return false;

    s.used.assign(vertices, 0);
    for (const std::uint32_t v : s.row_indices) s.used[v] = 1;
    s.prefix.resize(std::size_t{vertices} + 1);
    s.prefix[0] = 0;
    for (std::uint32_t v = 0; v < vertices; ++v) s.prefix[v + 1] = s.prefix[v] + s.used[v];
    const std::uint32_t count = s.prefix[vertices];

    const MeshVertexBuffer& vb = near.vertex_buffer;
    out.vertex_buffer = vb;
    out.vertex_buffer.vertex_count = count;
    std::array<std::uint32_t, 4> record{};
    std::array<std::uint32_t, 4> order{};
    std::uint32_t occupied = 0;
    for (std::uint32_t st = 0; st < 4; ++st) {
        record[st] = vb.vertex_size(st);
        const std::uint32_t declared = vb.stream_vertices[st];
        out.vertex_buffer.stream_vertices[st] = declared == vertices ? count : declared;
        if (record[st] > 0 && declared != 0) order[occupied++] = st;
    }
    std::sort(order.begin(), order.begin() + occupied,
              [&](std::uint32_t a, std::uint32_t b) { return vb.stream_offset[a] < vb.stream_offset[b]; });
    std::size_t cursor = 0;
    for (std::uint32_t i = 0; i < occupied; ++i) {
        const std::uint32_t st = order[i];
        out.vertex_buffer.stream_offset[st] = static_cast<std::uint32_t>(cursor);
        cursor += std::size_t{record[st]} * count;
    }
    out.vertices.assign(cursor, 0);
    for (std::uint32_t i = 0; i < occupied; ++i) {
        const std::uint32_t st = order[i];
        const std::uint8_t* from = near.vertices.data() + vb.stream_offset[st];
        std::uint8_t* to = out.vertices.data() + out.vertex_buffer.stream_offset[st];
        std::uint32_t v = 0;
        while (v < vertices) {
            if (!s.used[v]) { ++v; continue; }
            const std::uint32_t run = v;
            while (v < vertices && s.used[v]) ++v;
            std::memcpy(to + std::size_t{s.prefix[run]} * record[st], from + std::size_t{run} * record[st],
                        std::size_t{v - run} * record[st]);
        }
    }
    out.sources.resize(count);
    for (std::uint32_t v = 0; v < vertices; ++v) {
        if (s.used[v]) out.sources[s.prefix[v]] = near.sources[v];
    }

    out.index_buffer = near.index_buffer;
    out.index_buffer.index_count = static_cast<std::uint32_t>(s.row_indices.size());
    out.indices.resize(s.row_indices.size() * stride);
    for (std::size_t i = 0; i < s.row_indices.size(); ++i) write_index(out.indices.data() + i * stride, stride, s.prefix[s.row_indices[i]]);

    std::uint32_t begin = 0;
    for (std::size_t j = 0; j < near_draws.size(); ++j) {
        const std::uint32_t end = s.draw_ends[j];
        if (end == begin) continue;
        MeshDraw nd = near_draws[j];
        nd.first_index = begin;
        nd.index_count = end - begin;
        nd.first_vertex = s.prefix[near_draws[j].first_vertex];
        nd.vertex_count = s.prefix[near_draws[j].first_vertex + near_draws[j].vertex_count] - nd.first_vertex;
        plan.draws.push_back(nd);
        plan.draw_sources.push_back(near_draw_sources[j]);
        begin = end;
    }

    const MeshVertexElement* position = float3_position(out.vertex_buffer);
    out.row = near.row;
    bound_row(out.row, out.vertices.data() + out.vertex_buffer.stream_offset[position->stream] + position->offset,
              record[position->stream], count);
    out.content_changed = true;
    hash_row(out);
    plan.content = &out;
    plan.regenerated = true;
    return true;
}

// The levels a recipe asks for, or why the game could not draw them.
std::string band_refusal(std::span<const model::ModelLodBand> bands) {
    if (bands.size() > kMostLodTiers) {
        return "it asks for " + std::to_string(bands.size()) + " detail levels; the game's models have at most " + std::to_string(kMostLodTiers);
    }
    for (std::size_t i = 0; i < bands.size(); ++i) {
        const model::ModelLodBand& band = bands[i];
        const bool joined = band.from == (i == 0 ? 0.0f : bands[i - 1].to);
        const bool shares = i == 0 ? band.ratio == 1.0f : band.ratio > 0.0f && band.ratio <= 1.0f;
        if (joined && shares && std::isfinite(band.to) && band.to > band.from) continue;
        return "detail level " + std::to_string(i + 1) + " must start where the one before it ends, end further out, and hold part of the near level's triangles";
    }
    return {};
}

// The near vertices' normals and texture UVs, read from the root rows they came from. Stock lightmap UVs are not in the
// model, so that pair stays zero.
SteerValues steer_of(const MeshResourceReader& root, std::uint32_t root_row, std::span<const VertexSource> sources) {
    const std::vector<float> normals = root.normals(root_row), uv = root.texcoords(root_row, 0);
    SteerValues values(sources.size() * kSteerFloats, 0.0f);
    for (std::size_t v = 0; v < sources.size(); ++v) {
        const std::size_t from = sources[v].vertex;
        if (from * 3 + 3 <= normals.size()) set_steer(values, v * kSteerFloats, std::span(normals).subspan(from * 3, 3));
        if (from * 2 + 2 <= uv.size()) set_steer(values, v * kSteerFloats + 3, std::span(uv).subspan(from * 2, 2));
    }
    return values;
}

Result<KeepSet> refuse_keep(std::string message) { return refuse<KeepSet>("MODEL.KEEP.RANGE", std::move(message), "ModelEditBody"); }

// `kept` with the triangles of `taken` removed (keep_taken false) or alone kept (true). Only the
// rows `taken` touches are expanded to flags.
Result<KeepSet> combine(const KeepSet& kept, std::span<const std::uint32_t> row_triangles, std::span<const TriangleRef> taken,
                        bool keep_taken) {
    const std::size_t rows = row_triangles.size();
    if (!kept.empty() && kept.size() != rows) {
        return refuse_keep("the keep-set has " + std::to_string(kept.size()) + " rows and the near tier " + std::to_string(rows));
    }
    for (std::size_t r = 0; r < kept.size(); ++r) {
        for (const model::KeptRange& range : kept[r]) {
            if (std::uint64_t{range.first} + range.count > row_triangles[r]) {
                return refuse_keep("near row " + std::to_string(r) + " keeps triangles past its " + std::to_string(row_triangles[r]));
            }
        }
    }
    std::vector<TriangleRef> sorted(taken.begin(), taken.end());
    std::sort(sorted.begin(), sorted.end());
    for (const TriangleRef& t : sorted) {
        if (t.row >= rows || t.triangle >= row_triangles[t.row]) {
            return refuse_keep("taken triangle " + std::to_string(t.triangle) + " of near row " + std::to_string(t.row)
                               + " is outside the near tier");
        }
    }

    KeepSet out(rows);
    std::vector<std::uint8_t> flag;
    std::size_t next = 0;
    const std::uint8_t want = keep_taken ? 1 : 0;
    for (std::uint32_t r = 0; r < rows; ++r) {
        const std::vector<model::KeptRange> whole{{0, row_triangles[r]}};
        const std::vector<model::KeptRange>& ranges = kept.empty() ? whole : kept[r];
        const std::size_t first_taken = next;
        while (next < sorted.size() && sorted[next].row == r) ++next;
        if (first_taken == next) {
            if (!keep_taken) {
                for (const model::KeptRange& range : ranges) {
                    if (range.count > 0) out[r].push_back(range);
                }
            }
            continue;
        }
        flag.assign(row_triangles[r], 0);
        for (std::size_t i = first_taken; i < next; ++i) flag[sorted[i].triangle] = 1;
        for (const model::KeptRange& range : ranges) {
            const std::uint32_t end = range.first + range.count;
            for (std::uint32_t t = range.first; t < end;) {
                if (flag[t] != want) { ++t; continue; }
                const std::uint32_t start = t;
                while (t < end && flag[t] == want) ++t;
                if (!out[r].empty() && out[r].back().first + out[r].back().count == start) {
                    out[r].back().count += t - start;
                } else {
                    out[r].push_back({start, t - start});
                }
            }
        }
    }
    return Result<KeepSet>(std::move(out));
}

template <class T>
std::vector<T> gather(const std::vector<T>& from, std::span<const std::uint32_t> remap) {
    if (from.empty()) return {};
    std::vector<T> out;
    out.reserve(remap.size());
    for (const std::uint32_t v : remap) out.push_back(from[v]);
    return out;
}

}  // namespace

Result<DerivedModel> derive_model(const model::ModelEditBody& edit, std::span<const std::uint8_t> root_header,
                                  std::span<const std::uint8_t> root_gpu, std::uint64_t new_key,
                                  DeriveOptions options) {
    if (new_key == 0 || new_key == static_cast<std::uint64_t>(edit.base)) {
        return refuse("MODEL.DERIVE.KEY", "a derived model needs a key of its own, distinct from its root's");
    }
    for (std::size_t i = 1; i < edit.colour0_map.size(); ++i) {
        if (edit.colour0_map[i - 1].first >= edit.colour0_map[i].first) {
            return refuse("MODEL.DERIVE.COLOUR_MAP", "the COLOR0 map must be sorted by source colour with no colour twice");
        }
    }

    if (const std::string why = band_refusal(edit.lod_bands); !why.empty()) return refuse("MODEL.LOD.BANDS", why, "ModelEditBody");

    Result<MeshImage> decoded = decode_mesh_image(root_header, root_gpu);
    if (!decoded.has_value()) return forward(decoded.diagnostics());
    const MeshImage& root = decoded.value();
    const MeshResource& src = root.resource;
    Result<std::vector<MeshTablePlacement>> placed = mesh_table_placements(root_header);
    if (!placed.has_value()) return forward(placed.diagnostics());
    const std::vector<MeshTablePlacement>& root_tables = placed.value();
    if (root_tables.size() != kSlotCount || root.tables.size() != kSlotCount) {
        return refuse("MODEL.DERIVE.LAYOUT", "the header's table layout is not the 15-slot layout mesh surgery knows");
    }
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (root_tables[i].name != kSlotNames[i]) {
            return refuse("MODEL.DERIVE.LAYOUT", "header slot " + std::to_string(i) + " is '" + std::string(root_tables[i].name)
                                                     + "', expected '" + std::string(kSlotNames[i]) + "'");
        }
    }

    const auto rows = static_cast<std::uint32_t>(src.meshes.size());
    const auto draw_total = static_cast<std::uint32_t>(src.draws.size());
    std::vector<std::uint32_t> vb_owner(src.vertex_buffers.size(), kNone);
    std::vector<std::uint32_t> ib_owner(src.index_buffers.size(), kNone);
    std::vector<std::uint32_t> draw_owner(draw_total, kNone);
    for (std::uint32_t r = 0; r < rows; ++r) {
        const MeshRow& m = src.meshes[r];
        if (m.vertex_buffer >= vb_owner.size() || m.index_buffer >= ib_owner.size()) {
            return refuse("MODEL.DERIVE.ROW_BUFFER", "mesh row " + std::to_string(r) + " names a buffer the model does not hold");
        }
        if (vb_owner[m.vertex_buffer] != kNone || ib_owner[m.index_buffer] != kNone) {
            return refuse("MODEL.DERIVE.SHARED_BUFFER", "mesh row " + std::to_string(r) + " shares a buffer with another row");
        }
        vb_owner[m.vertex_buffer] = r;
        ib_owner[m.index_buffer] = r;
        if (std::uint64_t{m.draw_first} + m.draw_count > draw_total) {
            return refuse("MODEL.DERIVE.ROW_DRAWS", "mesh row " + std::to_string(r) + " names draws past the draw table");
        }
        const MeshIndexBuffer& ib = src.index_buffers[m.index_buffer];
        if ((ib.index_stride != 2 && ib.index_stride != 4) || ib.index_count % 3 != 0) {
            return refuse("MODEL.DERIVE.INDEX_BUFFER", "mesh row " + std::to_string(r) + "'s index buffer is not a list of 16- or 32-bit triangles");
        }
        const std::uint32_t vertex_count = src.vertex_buffers[m.vertex_buffer].vertex_count;
        for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count; ++d) {
            const MeshDraw& draw = src.draws[d];
            if (draw_owner[d] != kNone) {
                return refuse("MODEL.DERIVE.SHARED_DRAW", "draw " + std::to_string(d) + " belongs to two mesh rows");
            }
            draw_owner[d] = r;
            if (draw.first_index % 3 != 0 || draw.index_count % 3 != 0
                || std::uint64_t{draw.first_index} + draw.index_count > ib.index_count
                || std::uint64_t{draw.first_vertex} + draw.vertex_count > vertex_count) {
                return refuse("MODEL.DERIVE.DRAW_RANGE", "draw " + std::to_string(d) + " of mesh row " + std::to_string(r)
                                                             + " is not a whole-triangle range inside its row's buffers");
            }
        }
    }
    for (std::uint32_t d = 0; d < draw_total; ++d) {
        if (draw_owner[d] == kNone) {
            return refuse("MODEL.DERIVE.ORPHAN_DRAW", "draw " + std::to_string(d) + " belongs to no mesh row");
        }
    }

    const std::vector<std::uint32_t> near = src.rows_for_distance(0.0f);
    std::vector<std::uint32_t> near_position(rows, kNone);
    for (std::uint32_t i = 0; i < near.size(); ++i) {
        if (near[i] >= rows) return refuse("MODEL.DERIVE.LOD_RANGE", "the near LOD tier names a row past the mesh table");
        near_position[near[i]] = i;
    }
    if (!edit.kept.empty() && edit.kept.size() != near.size()) {
        return refuse("MODEL.DERIVE.KEPT_ROWS", "the recipe keeps triangles for " + std::to_string(edit.kept.size())
                                                    + " rows and the near tier has " + std::to_string(near.size()));
    }

    // Coarse tiers: the populated ones that are not the near tier. A cut regenerates them.
    std::vector<std::uint32_t> coarse_tier_at(rows, kNone);   // first row of a coarse tier -> its tier
    std::vector<std::uint32_t> coarse_tiers;
    std::vector<std::uint8_t> tier_covers(rows, 0);
    for (std::uint32_t i = 0; i < src.lod_tiers.size(); ++i) {
        const MeshLodTier& tier = src.lod_tiers[i];
        if (tier.row_span == 0) continue;
        if (std::uint64_t{tier.first_row} + tier.row_span > rows) {
            return refuse("MODEL.DERIVE.LOD_RANGE", "a LOD tier names rows past the mesh table");
        }
        for (std::uint32_t r = tier.first_row; r < tier.first_row + tier.row_span; ++r) ++tier_covers[r];
        if (near_position[tier.first_row] == kNone) {
            coarse_tier_at[tier.first_row] = i;
            coarse_tiers.push_back(i);
        }
    }
    bool cut_requested = !edit.cuts.empty();
    for (std::uint32_t i = 0; i < edit.kept.size() && !cut_requested; ++i) {
        std::uint64_t kept_count = 0;
        for (const model::KeptRange& range : edit.kept[i]) kept_count += range.count;
        cut_requested = kept_count != src.index_buffers[src.meshes[near[i]].index_buffer].index_count / 3;
    }
    const bool own_bands = !edit.lod_bands.empty();
    const bool regenerate = own_bands || (cut_requested && !coarse_tiers.empty());
    if (regenerate && !own_bands) {
        for (std::uint32_t r = 0; r < rows; ++r) {
            if (tier_covers[r] != 1) {
                return refuse("MODEL.DERIVE.LOD_RANGE", "the LOD tiers do not partition the mesh rows, so the coarse rows a cut replaces are unknown");
            }
        }
    }

    const std::int64_t shift = options.inject_copy_offset;
    DerivedModel out;
    std::vector<RowOut> row_out(rows);
    std::vector<std::uint8_t> row_alive(rows, 0);
    std::vector<MeshDraw> draw_out(src.draws);
    std::vector<std::uint8_t> draw_alive(draw_total, 1);
    std::vector<std::uint8_t> triangle_kept;
    std::vector<std::uint32_t> triangle_prefix;
    std::vector<std::uint8_t> vertex_use;
    std::vector<std::uint32_t> vertex_prefix;
    bool vertex_counts_kept = true;

    for (std::uint32_t r = 0; r < rows; ++r) {
        const MeshRow& m = src.meshes[r];
        if (regenerate && near_position[r] == kNone) {
            for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count; ++d) draw_alive[d] = 0;
            continue;
        }
        const MeshVertexBuffer& vb = src.vertex_buffers[m.vertex_buffer];
        const MeshIndexBuffer& ib = src.index_buffers[m.index_buffer];
        const std::vector<std::uint8_t>& root_vertices = root.vertex_streams[m.vertex_buffer];
        const std::vector<std::uint8_t>& root_indices = root.index_streams[m.index_buffer];
        const std::uint32_t stride = ib.index_stride;
        const std::uint32_t triangles = ib.index_count / 3;
        const std::uint32_t vertices = vb.vertex_count;

        if (edit.kept.empty() || near_position[r] == kNone) {
            triangle_kept.assign(triangles, 1);
        } else {
            triangle_kept.assign(triangles, 0);
            std::uint64_t next_free = 0;
            for (const model::KeptRange& range : edit.kept[near_position[r]]) {
                const std::uint64_t end = std::uint64_t{range.first} + range.count;
                if (range.count == 0 || range.first < next_free || end > triangles) {
                    return refuse("MODEL.DERIVE.KEPT_RANGE", "near row " + std::to_string(near_position[r])
                                                                 + "'s kept ranges must be non-empty, ascending, disjoint and within its "
                                                                 + std::to_string(triangles) + " triangles");
                }
                std::fill(triangle_kept.begin() + range.first, triangle_kept.begin() + static_cast<std::ptrdiff_t>(end), std::uint8_t{1});
                next_free = end;
            }
        }
        triangle_prefix.resize(std::size_t{triangles} + 1);
        triangle_prefix[0] = 0;
        for (std::uint32_t t = 0; t < triangles; ++t) triangle_prefix[t + 1] = triangle_prefix[t] + triangle_kept[t];
        const std::uint32_t kept_triangles = triangle_prefix[triangles];
        if (triangles > 0 && kept_triangles == 0) {
            for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count; ++d) draw_alive[d] = 0;
            continue;
        }

        // 1: used only by removed triangles (dropped); 2: used by a kept one; 0: unused (kept).
        vertex_use.assign(vertices, 0);
        for (std::uint32_t t = 0; t < triangles; ++t) {
            const std::uint8_t use = triangle_kept[t] ? 2 : 1;
            for (std::uint32_t k = 0; k < 3; ++k) {
                const std::uint32_t v = read_index(root_indices.data() + (std::size_t{t} * 3 + k) * stride, stride);
                if (v >= vertices) {
                    return refuse("MODEL.DERIVE.INDEX_RANGE", "mesh row " + std::to_string(r) + " indexes vertex " + std::to_string(v)
                                                                  + " of " + std::to_string(vertices));
                }
                vertex_use[v] |= use;
            }
        }
        vertex_prefix.resize(std::size_t{vertices} + 1);
        vertex_prefix[0] = 0;
        for (std::uint32_t v = 0; v < vertices; ++v) vertex_prefix[v + 1] = vertex_prefix[v] + (vertex_use[v] != 1 ? 1u : 0u);
        const std::uint32_t kept_vertices = vertex_prefix[vertices];
        if (kept_vertices != vertices) vertex_counts_kept = false;

        RowOut& o = row_out[r];
        o.vertex_buffer = vb;
        o.vertex_buffer.vertex_count = kept_vertices;

        std::array<std::uint32_t, 4> record{};
        std::array<bool, 4> holds_records{};
        std::array<std::uint32_t, 4> order{};
        std::uint32_t occupied = 0;
        for (std::uint32_t s = 0; s < 4; ++s) {
            record[s] = vb.vertex_size(s);
            const std::uint32_t declared = vb.stream_vertices[s];
            if (record[s] > 0 && declared != 0 && declared != vertices) {
                return refuse("MODEL.DERIVE.STREAM_COUNT", "mesh row " + std::to_string(r) + " stream " + std::to_string(s) + " declares "
                                                               + std::to_string(declared) + " vertices of " + std::to_string(vertices));
            }
            o.vertex_buffer.stream_vertices[s] = declared == vertices ? kept_vertices : declared;
            holds_records[s] = record[s] > 0 && declared != 0 && vertices > 0;
            if (holds_records[s]) order[occupied++] = s;
        }
        std::sort(order.begin(), order.begin() + occupied,
                  [&](std::uint32_t a, std::uint32_t b) { return vb.stream_offset[a] < vb.stream_offset[b]; });
        // The game sizes a vertex buffer as vertex count x summed strides (every stock model packs its
        // streams), so a gap between streams pushes the last records past the end and they read as zero.
        std::size_t cursor = 0;
        for (std::uint32_t i = 0; i < occupied; ++i) {
            const std::uint32_t s = order[i];
            if (i > 0) cursor += options.inject_stream_gap;
            o.vertex_buffer.stream_offset[s] = static_cast<std::uint32_t>(cursor);
            cursor += std::size_t{record[s]} * kept_vertices;
        }
        o.vertices.assign(cursor, 0);

        for (std::uint32_t i = 0; i < occupied; ++i) {
            const std::uint32_t s = order[i];
            const std::uint8_t* from = root_vertices.data() + vb.stream_offset[s];
            std::uint8_t* to = o.vertices.data() + o.vertex_buffer.stream_offset[s];
            std::uint32_t v = 0;
            while (v < vertices) {
                if (vertex_use[v] == 1) { ++v; continue; }
                const std::uint32_t run = v;
                while (v < vertices && vertex_use[v] != 1) ++v;
                copy_records(to + std::size_t{vertex_prefix[run]} * record[s], from, run, v - run, vertices, record[s], shift);
            }
        }
        const MeshVertexElement* colour0 = vb.find(MeshUsage::Color, 0);
        if (!edit.colour0_map.empty() && colour0 != nullptr && colour0->type == static_cast<std::uint8_t>(MeshCompType::Unorm8)
            && colour0->components == 4 && colour0->stream < 4 && holds_records[colour0->stream]) {
            std::uint8_t* at = o.vertices.data() + o.vertex_buffer.stream_offset[colour0->stream] + colour0->offset;
            const std::uint32_t step = record[colour0->stream];
            for (std::uint32_t v = 0; v < kept_vertices; ++v, at += step) {
                std::uint32_t c = 0;
                std::memcpy(&c, at, 4);
                const auto hit = std::lower_bound(edit.colour0_map.begin(), edit.colour0_map.end(), c,
                                                  [](const std::pair<std::uint32_t, std::uint32_t>& e, std::uint32_t key) { return e.first < key; });
                if (hit == edit.colour0_map.end() || hit->first != c) continue;
                c = (hit->second & kRgbMask) | (c & ~kRgbMask);
                std::memcpy(at, &c, 4);
            }
        }

        o.index_buffer = ib;
        o.index_buffer.index_count = kept_triangles * 3;
        o.indices.resize(std::size_t{kept_triangles} * 3 * stride);
        std::uint8_t* write = o.indices.data();
        for (std::uint32_t t = 0; t < triangles; ++t) {
            if (!triangle_kept[t]) continue;
            for (std::uint32_t k = 0; k < 3; ++k, write += stride) {
                const std::uint32_t v = read_index(root_indices.data() + (std::size_t{t} * 3 + k) * stride, stride);
                write_index(write, stride, vertex_prefix[v]);
            }
        }

        for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count; ++d) {
            const MeshDraw& draw = src.draws[d];
            const std::uint32_t first = draw.first_index / 3;
            const std::uint32_t end = first + draw.index_count / 3;
            const std::uint32_t kept = triangle_prefix[end] - triangle_prefix[first];
            if (draw.index_count > 0 && kept == 0) {
                draw_alive[d] = 0;
                continue;
            }
            MeshDraw& nd = draw_out[d];
            nd.first_index = triangle_prefix[first] * 3;
            nd.index_count = kept * 3;
            nd.first_vertex = vertex_prefix[draw.first_vertex];
            nd.vertex_count = vertex_prefix[draw.first_vertex + draw.vertex_count] - vertex_prefix[draw.first_vertex];
        }

        o.row = m;
        const MeshVertexElement* position = float3_position(o.vertex_buffer);
        if ((kept_vertices != vertices || kept_triangles != triangles || (regenerate && triangles > 0)) && (position == nullptr || !holds_records[position->stream])) {
            return refuse("MODEL.DERIVE.POSITION_FORMAT", "mesh row " + std::to_string(r) + " has no float3 position to bound or simplify its kept vertices with");
        }
        if (kept_vertices != vertices || kept_triangles != triangles) {
            bound_row(o.row, o.vertices.data() + o.vertex_buffer.stream_offset[position->stream] + position->offset,
                      record[position->stream], kept_vertices);
        }

        o.content_changed = o.vertices != root_vertices || o.indices != root_indices;
        if (o.content_changed) hash_row(o);

        o.sources.resize(kept_vertices);
        for (std::uint32_t v = 0; v < vertices; ++v) {
            if (vertex_use[v] != 1) o.sources[vertex_prefix[v]] = VertexSource{r, v};
        }
        if (!edit.cuts.empty() && near_position[r] != kNone) {
            CutRow cut{o.vertex_buffer, std::move(o.vertices), stride, std::move(o.indices), {}, {}, std::move(o.sources)};
            cut.draws.assign(draw_out.begin() + m.draw_first, draw_out.begin() + m.draw_first + m.draw_count);
            cut.draw_alive.assign(draw_alive.begin() + m.draw_first, draw_alive.begin() + m.draw_first + m.draw_count);
            RowCutStats cut_stats;
            std::string error;
            if (!cut_mesh_row(cut, edit.cuts, cut_stats, error)) return refuse("MODEL.CUT.ROW", "mesh row " + std::to_string(r) + ": " + error);
            o.vertex_buffer = cut.vertex_buffer;
            o.vertices = std::move(cut.vertices);
            o.indices = std::move(cut.indices);
            o.sources = std::move(cut.sources);
            o.index_buffer.index_count = static_cast<std::uint32_t>(o.indices.size() / stride);
            std::copy(cut.draws.begin(), cut.draws.end(), draw_out.begin() + m.draw_first);
            std::copy(cut.draw_alive.begin(), cut.draw_alive.end(), draw_alive.begin() + m.draw_first);
            out.stats.cut_replaced += cut_stats.replaced;
            out.stats.cut_caps += cut_stats.caps;
            out.stats.cut_open_chains += cut_stats.open_chains;
            if (cut_stats.replaced > 0) {
                vertex_counts_kept = false;
                if (o.indices.empty()) continue;
                const MeshVertexElement* cut_position = float3_position(o.vertex_buffer);
                bound_row(o.row, o.vertices.data() + o.vertex_buffer.stream_offset[cut_position->stream] + cut_position->offset,
                          o.vertex_buffer.vertex_size(cut_position->stream), o.vertex_buffer.vertex_count);
                o.content_changed = true;
                hash_row(o);
            }
        }
        row_alive[r] = 1;
        ++out.stats.rows_copied;
    }

    // LOD regeneration (6.5): each near row is simplified per draw into every coarse tier, with the
    // target triangle share the root's tier had, or the recipe's own levels say.
    struct CoarseTier {
        std::size_t tier{};
        double      ratio{};
        float       from{};
    };
    std::vector<CoarseTier> coarse;
    std::vector<std::vector<RowPlan>> tier_plans(own_bands ? edit.lod_bands.size() : src.lod_tiers.size());
    std::vector<RowOut> regen_out;
    std::uint32_t kept_full_rows = 0;
    if (regenerate) {
        auto tier_triangles = [&](const MeshLodTier& tier) {
            double sum = 0.0;
            for (std::uint32_t r = tier.first_row; r < tier.first_row + tier.row_span; ++r) {
                sum += src.index_buffers[src.meshes[r].index_buffer].index_count / 3;
            }
            return sum;
        };
        double near_triangles = 0.0;
        for (const std::uint32_t r : near) near_triangles += src.index_buffers[src.meshes[r].index_buffer].index_count / 3;
        if (own_bands) {
            for (std::size_t i = 1; i < edit.lod_bands.size(); ++i) coarse.push_back({i, edit.lod_bands[i].ratio, edit.lod_bands[i].from});
        } else {
            for (const std::uint32_t t : coarse_tiers) {
                coarse.push_back({t, near_triangles > 0.0 ? std::min(1.0, tier_triangles(src.lod_tiers[t]) / near_triangles) : 1.0, 0.0f});
            }
        }
        SimplifyRules rules;
        rules.options = meshopt_SimplifyErrorAbsolute | (options.inject_unlocked_border ? 0u : unsigned{meshopt_SimplifyLockBorder});
        rules.guarded = !options.inject_unguarded_lod;
        MeshResourceReader root_reader;
        std::string root_error;
        if (own_bands && !root_reader.decode(root_header, root_gpu, root_error)) return refuse("MODEL.DERIVE.LOD_RANGE", root_error);
        regen_out.reserve(near.size() * coarse.size());
        LodScratch scratch;
        std::vector<MeshDraw> near_draws;
        std::vector<std::uint32_t> near_draw_sources;
        for (const std::uint32_t r : near) {
            if (!row_alive[r]) continue;
            const RowOut& o = row_out[r];
            const MeshRow& m = src.meshes[r];
            near_draws.clear();
            near_draw_sources.clear();
            for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count; ++d) {
                if (!draw_alive[d]) continue;
                near_draws.push_back(draw_out[d]);
                near_draw_sources.push_back(d);
            }
            const MeshVertexElement* position = float3_position(o.vertex_buffer);
            const std::uint32_t step = o.vertex_buffer.vertex_size(position->stream);
            const std::uint8_t* at = o.vertices.data() + o.vertex_buffer.stream_offset[position->stream] + position->offset;
            scratch.positions.resize(std::size_t{o.vertex_buffer.vertex_count} * 3);
            for (std::uint32_t v = 0; v < o.vertex_buffer.vertex_count; ++v) std::memcpy(&scratch.positions[std::size_t{v} * 3], at + std::size_t{v} * step, 12);
            const SteerValues steer = own_bands ? steer_of(root_reader, r, o.sources) : SteerValues{};
            for (const CoarseTier& level : coarse) {
                if (own_bands) rules.tolerance = band_tolerance(level.from, o.row.sphere[3]);
                RowOut& lod = regen_out.emplace_back();
                RowPlan plan;
                plan.source_row = r;
                bool kept_full = false;
                if (regenerate_row(o, near_draws, near_draw_sources, level.ratio, rules, own_bands ? &steer : nullptr, scratch, lod, plan, kept_full)) {
                    tier_plans[level.tier].push_back(std::move(plan));
                    kept_full_rows += kept_full ? 1u : 0u;
                } else {
                    regen_out.pop_back();
                }
            }
        }
    }

    // Output rows in root row order; a coarse tier's regenerated rows stand where its root rows stood.
    std::vector<RowPlan> plans;
    plans.reserve(rows + regen_out.size());
    std::vector<std::uint32_t> plans_before(std::size_t{rows} + 1, 0);
    for (std::uint32_t r = 0; r < rows; ++r) {
        plans_before[r] = static_cast<std::uint32_t>(plans.size());
        if (regenerate && !own_bands && coarse_tier_at[r] != kNone) {
            for (RowPlan& plan : tier_plans[coarse_tier_at[r]]) plans.push_back(std::move(plan));
        }
        if (!row_alive[r]) continue;
        RowPlan plan;
        plan.content = &row_out[r];
        plan.source_row = r;
        for (std::uint32_t d = src.meshes[r].draw_first; d < src.meshes[r].draw_first + src.meshes[r].draw_count; ++d) {
            if (!draw_alive[d]) continue;
            plan.draws.push_back(draw_out[d]);
            plan.draw_sources.push_back(d);
        }
        plans.push_back(std::move(plan));
    }
    plans_before[rows] = static_cast<std::uint32_t>(plans.size());
    // The recipe's own levels: the near rows, then each coarser level's rows.
    std::vector<MeshLodTier> band_tiers;
    if (own_bands) {
        const auto root_last = std::find_if(src.lod_tiers.rbegin(), src.lod_tiers.rend(), [](const MeshLodTier& tier) { return tier.row_span != 0; });
        for (std::size_t i = 0; i < edit.lod_bands.size(); ++i) {
            const model::ModelLodBand& band = edit.lod_bands[i];
            const auto first = i == 0 ? 0u : static_cast<std::uint32_t>(plans.size());
            for (RowPlan& plan : tier_plans[i]) plans.push_back(std::move(plan));
            const auto span = static_cast<std::uint32_t>(plans.size()) - first;
            const bool last = i + 1 == edit.lod_bands.size();
            const bool root_end = last && root_last != src.lod_tiers.rend() && root_last->far0 == band.to;
            const float gone = root_end ? root_last->far1 : last ? band.to : band.to * (1.0f + kLodFadeWidth);
            band_tiers.push_back({span == 0 ? kEmptyTierFirstRow : first, span, band.from, band.from, band.to, gone});
        }
    }
    const auto alive_rows = static_cast<std::uint32_t>(plans.size());
    if (alive_rows == 0) return refuse("MODEL.DERIVE.EMPTY", "the recipe keeps no triangle of the model");

    // Buffers: the root's survivors in root order, then the regenerated rows' in row order. Each
    // output entity remembers the root entity whose header residue and alignment it takes.
    MeshImage img;
    MeshResource& res = img.resource;
    std::vector<std::uint32_t> vb_source;
    std::vector<std::uint32_t> ib_source;
    std::vector<std::uint32_t> vb_index(src.vertex_buffers.size(), kNone);
    std::vector<std::uint32_t> ib_index(src.index_buffers.size(), kNone);
    for (std::uint32_t i = 0; i < src.vertex_buffers.size(); ++i) {
        const std::uint32_t owner = vb_owner[i];
        if (owner != kNone && !row_alive[owner]) continue;
        vb_index[i] = static_cast<std::uint32_t>(vb_source.size());
        vb_source.push_back(i);
        if (owner == kNone) {
            res.vertex_buffers.push_back(src.vertex_buffers[i]);
            img.vertex_streams.push_back(root.vertex_streams[i]);
        } else {
            res.vertex_buffers.push_back(row_out[owner].vertex_buffer);
            img.vertex_streams.push_back(std::move(row_out[owner].vertices));
        }
    }
    for (std::uint32_t i = 0; i < src.index_buffers.size(); ++i) {
        const std::uint32_t owner = ib_owner[i];
        if (owner != kNone && !row_alive[owner]) continue;
        ib_index[i] = static_cast<std::uint32_t>(ib_source.size());
        ib_source.push_back(i);
        if (owner == kNone) {
            res.index_buffers.push_back(src.index_buffers[i]);
            img.index_streams.push_back(root.index_streams[i]);
        } else {
            res.index_buffers.push_back(row_out[owner].index_buffer);
            img.index_streams.push_back(std::move(row_out[owner].indices));
        }
    }
    const std::size_t root_vertex_buffers = res.vertex_buffers.size();
    const std::size_t root_index_buffers = res.index_buffers.size();
    std::vector<std::uint32_t> row_source;
    std::vector<std::uint32_t> draw_source;
    row_source.reserve(alive_rows);
    out.vertex_source.reserve(alive_rows);
    for (RowPlan& plan : plans) {
        const MeshRow& m = src.meshes[plan.source_row];
        if (plan.regenerated) {
            plan.vertex_buffer = static_cast<std::uint32_t>(vb_source.size());
            vb_source.push_back(m.vertex_buffer);
            res.vertex_buffers.push_back(plan.content->vertex_buffer);
            img.vertex_streams.push_back(std::move(plan.content->vertices));
            plan.index_buffer = static_cast<std::uint32_t>(ib_source.size());
            ib_source.push_back(m.index_buffer);
            res.index_buffers.push_back(plan.content->index_buffer);
            img.index_streams.push_back(std::move(plan.content->indices));
        } else {
            plan.vertex_buffer = vb_index[m.vertex_buffer];
            plan.index_buffer = ib_index[m.index_buffer];
        }
        MeshRow row = plan.content->row;
        row.vertex_buffer = plan.vertex_buffer;
        row.index_buffer = plan.index_buffer;
        row.draw_first = static_cast<std::uint32_t>(res.draws.size());
        row.draw_count = static_cast<std::uint32_t>(plan.draws.size());
        res.meshes.push_back(row);
        res.draws.insert(res.draws.end(), plan.draws.begin(), plan.draws.end());
        draw_source.insert(draw_source.end(), plan.draw_sources.begin(), plan.draw_sources.end());
        row_source.push_back(plan.source_row);
        out.vertex_source.push_back(std::move(plan.content->sources));
    }
    const bool row_preserving = !regenerate && alive_rows == rows && res.draws.size() == draw_total && vertex_counts_kept;

    res.material_names = src.material_names;
    for (const auto& [from, to] : edit.materials) {
        bool found = false;
        for (std::uint64_t& name : res.material_names) {
            if (name == static_cast<std::uint64_t>(from)) {
                name = static_cast<std::uint64_t>(to);
                found = true;
            }
        }
        if (!found) {
            return refuse("MODEL.DERIVE.MATERIAL_ABSENT", "the recipe replaces a material the root model does not name");
        }
    }

    res.lod_tiers = own_bands ? band_tiers : src.lod_tiers;
    for (MeshLodTier& tier : res.lod_tiers) {
        if (own_bands || tier.row_span == 0) continue;
        const std::uint32_t first = plans_before[tier.first_row];
        const std::uint32_t span = plans_before[tier.first_row + tier.row_span] - first;
        tier.first_row = span == 0 ? kEmptyTierFirstRow : first;
        tier.row_span = span;
    }

    // GPU layout: the root's surviving buffers in their root order, each keeping its root alignment,
    // then the regenerated buffers, aligned as the near buffers they were made from.
    struct Placed { std::size_t root_offset; std::size_t alignment; std::size_t extent; std::uint32_t* offset; };
    std::vector<Placed> gpu_items;
    std::vector<Placed> regen_items;
    gpu_items.reserve(res.vertex_buffers.size() + res.index_buffers.size());
    std::size_t root_end = 0;
    for (std::size_t i = 0; i < src.vertex_buffers.size(); ++i) {
        root_end = std::max(root_end, src.vertex_buffers[i].gpu_offset + root.vertex_streams[i].size());
    }
    for (std::size_t i = 0; i < src.index_buffers.size(); ++i) {
        root_end = std::max(root_end, src.index_buffers[i].gpu_offset + root.index_streams[i].size());
    }
    for (std::size_t i = 0; i < res.vertex_buffers.size(); ++i) {
        const std::size_t root_offset = src.vertex_buffers[vb_source[i]].gpu_offset;
        Placed item{root_offset, alignment_of(root_offset), img.vertex_streams[i].size(), &res.vertex_buffers[i].gpu_offset};
        (i < root_vertex_buffers ? gpu_items : regen_items).push_back(item);
    }
    for (std::size_t i = 0; i < res.index_buffers.size(); ++i) {
        const std::size_t root_offset = src.index_buffers[ib_source[i]].gpu_offset;
        Placed item{root_offset, alignment_of(root_offset), img.index_streams[i].size(), &res.index_buffers[i].gpu_offset};
        (i < root_index_buffers ? gpu_items : regen_items).push_back(item);
    }
    if (root.gpu_size < root_end) return refuse("MODEL.DERIVE.GPU_SIZE", "the root's GPU size is smaller than its buffers");
    std::stable_sort(gpu_items.begin(), gpu_items.end(), [](const Placed& a, const Placed& b) { return a.root_offset < b.root_offset; });
    bool gpu_layout_kept = regen_items.empty() && gpu_items.size() == src.vertex_buffers.size() + src.index_buffers.size();
    gpu_items.insert(gpu_items.end(), regen_items.begin(), regen_items.end());
    std::size_t gpu_cursor = 0;
    for (const Placed& item : gpu_items) {
        const std::size_t at = align_up(gpu_cursor, item.alignment);
        *item.offset = static_cast<std::uint32_t>(at);
        gpu_cursor = at + item.extent;
        gpu_layout_kept = gpu_layout_kept && at == item.root_offset;
    }
    img.gpu_size = gpu_cursor + (root.gpu_size - root_end);
    gpu_layout_kept = gpu_layout_kept && img.gpu_size == root.gpu_size && gpu_cursor == root_end;
    if (gpu_layout_kept) img.gpu_residue = root.gpu_residue;

    // Descriptors. A row-preserving recipe keeps the root's; a row-changing one takes the authored
    // law for counts, capacities and sizes, and the +800 mesh bits clear. The shaderset table is
    // kept whole (X2): stock ships rows that no draw names, and every draw's +44 stays valid.
    img.tables = root.tables;
    img.raw_tables = root.raw_tables;
    // Every stock shaderset row's +8 symbol is the material its +20 index names (5,173 of 5,173 rows), so a
    // renamed material renames its rows too.
    std::vector<std::uint8_t>& shaderset_rows = img.raw_tables[kSlotShaderSets];
    for (std::size_t at = 0; at + kShaderSetRowBytes <= shaderset_rows.size(); at += kShaderSetRowBytes) {
        std::uint64_t element = 0;
        std::uint32_t material = 0;
        std::memcpy(&element, shaderset_rows.data() + at + 8, 8);
        std::memcpy(&material, shaderset_rows.data() + at + 20, 4);
        if (material < src.material_names.size() && element == src.material_names[material]) {
            std::memcpy(shaderset_rows.data() + at + 8, &res.material_names[material], 8);
        }
    }
    if (!row_preserving) {
        for (std::size_t i = 0; i < kSlotCount; ++i) {
            // decode_mesh_image holds only the unmodelled tables as raw rows.
            if (i == kSlotShaderSets || i == kSlotMeshBits || root.raw_tables[i].empty()) continue;
            return refuse("MODEL.DERIVE.UNMODELLED_TABLE", "table '" + std::string(kSlotNames[i])
                                                               + "' holds rows a row-changing recipe cannot renumber");
        }
        const std::size_t mesh_bit_words = (std::size_t{alive_rows} + 63) / 64;
        img.raw_tables[kSlotMeshBits].assign(mesh_bit_words * root_tables[kSlotMeshBits].stride, 0);
        const std::pair<std::size_t, std::size_t> counts[] = {
            {kSlotMeshes, res.meshes.size()}, {kSlotDraws, res.draws.size()}, {kSlotVertexBuffers, res.vertex_buffers.size()},
            {kSlotIndexBuffers, res.index_buffers.size()}, {kSlotLodTiers, res.lod_tiers.size()}, {kSlotMeshBits, mesh_bit_words}};
        for (const auto& [slot, count] : counts) {
            MeshTableMeta& meta = img.tables[slot];
            if (slot == kSlotLodTiers && !own_bands) continue;
            meta.count = count;
            meta.capacity = slot == kSlotMeshBits ? std::max<std::uint64_t>(count, kMeshBitsCapacity) : count;
            meta.size = meta.capacity * root_tables[slot].stride;
        }
    }

    std::array<std::size_t, kSlotCount> new_offset{};
    std::size_t header_size = kFixedHeaderBytes;
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (img.tables[i].count == 0) continue;
        header_size = align_up(header_size, std::max<std::size_t>(img.tables[i].alignment, root_tables[i].align_floor));
        new_offset[i] = header_size;
        header_size += static_cast<std::size_t>(img.tables[i].count) * root_tables[i].stride;
    }

    // Header residue follows the root entity each output entity was made from; padding bytes can
    // stay only where the layout is the root's.
    const std::vector<std::uint32_t>* slot_source[kSlotCount]{};
    slot_source[kSlotMeshes] = &row_source;
    slot_source[kSlotDraws] = &draw_source;
    slot_source[kSlotVertexBuffers] = &vb_source;
    slot_source[kSlotIndexBuffers] = &ib_source;
    std::vector<std::uint8_t> rewritten(header_size, 0);
    std::vector<std::pair<std::size_t, std::uint64_t>> words;
    words.emplace_back(kMeshRowCountOffset, std::uint64_t{alive_rows});
    if (!row_preserving) words.emplace_back(kLightMapOffset, kModelNoLightMap);
    for (std::uint32_t k = 0; k < alive_rows; ++k) {
        if (!plans[k].content->content_changed) continue;
        const std::size_t base = new_offset[kSlotMeshes] + std::size_t{k} * root_tables[kSlotMeshes].stride;
        for (std::size_t w = 0; w < 3; ++w) words.emplace_back(base + kMeshHashWords[w], plans[k].content->hashes[w]);
    }
    for (const auto& [offset, value] : words) std::fill_n(rewritten.begin() + static_cast<std::ptrdiff_t>(offset), 8, std::uint8_t{1});

    img.header_residue.reserve(root.header_residue.size() + 8 * words.size());
    auto keep = [&](std::size_t offset, std::uint8_t byte) {
        if (offset < rewritten.size() && !rewritten[offset]) img.header_residue.emplace_back(static_cast<std::uint32_t>(offset), byte);
    };
    // residue_of[slot][root entity] = (byte within the row, value)
    std::array<std::vector<std::vector<std::pair<std::uint32_t, std::uint8_t>>>, kSlotCount> residue_of;
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (slot_source[i] != nullptr) residue_of[i].resize(root_tables[i].count);
    }
    for (const auto& [offset, byte] : root.header_residue) {
        if (offset < kFixedHeaderBytes) {
            keep(offset, byte);
            continue;
        }
        bool in_table = false;
        for (std::size_t i = 0; i < kSlotCount && !in_table; ++i) {
            const MeshTablePlacement& p = root_tables[i];
            if (p.count == 0 || offset < p.payload_offset || offset >= p.payload_offset + p.count * p.stride) continue;
            in_table = true;
            const auto row = static_cast<std::uint32_t>((offset - p.payload_offset) / p.stride);
            const auto within = static_cast<std::uint32_t>((offset - p.payload_offset) % p.stride);
            if (slot_source[i] != nullptr) {
                residue_of[i][row].emplace_back(within, byte);
            } else if (row_preserving) {
                keep(new_offset[i] + std::size_t{row} * p.stride + within, byte);
            }
        }
        if (!in_table && row_preserving) keep(offset, byte);
    }
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (slot_source[i] == nullptr) continue;
        const std::vector<std::uint32_t>& source = *slot_source[i];
        for (std::size_t k = 0; k < source.size(); ++k) {
            if (source[k] >= residue_of[i].size()) continue;
            for (const auto& [within, byte] : residue_of[i][source[k]]) keep(new_offset[i] + k * root_tables[i].stride + within, byte);
        }
    }
    for (const auto& [offset, value] : words) {
        for (std::size_t k = 0; k < 8; ++k) {
            const auto byte = static_cast<std::uint8_t>(value >> (8 * k));
            if (byte != 0) img.header_residue.emplace_back(static_cast<std::uint32_t>(offset + k), byte);
        }
    }
    std::sort(img.header_residue.begin(), img.header_residue.end());

    Result<MeshBlobPair> authored = author_mesh_resource(img);
    if (!authored.has_value()) return forward(authored.diagnostics());
    Result<std::vector<MeshTablePlacement>> check = mesh_table_placements(authored.value().header);
    if (!check.has_value()) return forward(check.diagnostics());
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (check.value()[i].count != 0 && check.value()[i].payload_offset != new_offset[i]) {
            return refuse("MODEL.DERIVE.LAYOUT", "table '" + std::string(kSlotNames[i]) + "' landed somewhere other than where its residue was placed");
        }
    }
    Result<ModelLoadFacts> facts = model_load_facts(authored.value().header);
    if (!facts.has_value()) {
        std::vector<Diagnostic> diags(facts.diagnostics().begin(), facts.diagnostics().end());
        const std::string why = diags.empty() ? std::string("model_load_facts refused it") : diags.front().code + ": " + diags.front().message;
        return refuse("MODEL.DERIVE.LOAD_FACTS", "the derived model would not load (" + why + ")");
    }

    out.bytes = std::move(authored.value());
    out.row_preserving = row_preserving;
    Result<DerivedModel> derived(std::move(out));
    if (kept_full_rows > 0) {
        Diagnostic d;
        d.severity = Severity::Warning;
        d.code = "MODEL.LOD.KEPT_FULL";
        d.message = std::to_string(kept_full_rows) + " regenerated LOD row(s) keep full detail: simplifying them kept more than 90% of their triangles";
        d.subject = "CGInstancedModelResourceWin10";
        derived.add(std::move(d));
    }
    return derived;
}

Result<SimplifiedBody> simplify_mesh_body(const model::MeshBody& near, float ratio, float from_m, std::span<const std::uint32_t> second_paint) {
    const std::size_t vertices = near.positions.size();
    const auto outside = [&](const model::MeshSubmesh& sm) {
        return std::uint64_t{sm.first_index} + sm.index_count > near.indices.size() || sm.index_count % 3 != 0;
    };
    if (std::ranges::any_of(near.indices, [&](std::uint32_t v) { return v >= vertices; }) || std::ranges::any_of(near.submeshes, outside) || (!second_paint.empty() && second_paint.size() != vertices)) {
        return refuse<SimplifiedBody>("MODEL.LOD.BODY", "the model's triangles name points it does not hold", "MeshBody");
    }

    LodScratch s;
    s.positions.resize(vertices * 3);
    SteerValues steer(vertices * kSteerFloats, 0.0f);
    const bool normals = near.normals.size() == vertices, uv0 = near.uv0.size() == vertices, uv1 = near.uv1_lightmap.size() == vertices,
               paint = near.colors_rgba8.size() == vertices;
    float reach2 = 0.0f;
    Vec3 lo{}, hi{};
    if (vertices > 0) lo = hi = near.positions[0];
    for (std::size_t v = 0; v < vertices; ++v) {
        const Vec3 p = near.positions[v];
        const float at[3] = {p.x, p.y, p.z};
        std::copy(at, at + 3, s.positions.begin() + static_cast<std::ptrdiff_t>(v * 3));
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        if (normals) set_steer(steer, v * kSteerFloats, std::array{near.normals[v].x, near.normals[v].y, near.normals[v].z});
        if (uv0) set_steer(steer, v * kSteerFloats + 3, std::array{near.uv0[v].x, near.uv0[v].y});
        if (uv1) set_steer(steer, v * kSteerFloats + 5, std::array{near.uv1_lightmap[v].x, near.uv1_lightmap[v].y});
        const std::uint32_t paints[] = {paint ? near.colors_rgba8[v] : 0, second_paint.empty() ? 0 : second_paint[v]};
        for (std::size_t k = 0; k < 8; ++k) steer[v * kSteerFloats + kSteerPaint + k] = static_cast<float>(paints[k / 4] >> (8 * (k % 4)) & 0xFF) / 255.0f;
    }
    for (const Vec3 p : near.positions) {
        const float dx = p.x - 0.5f * (lo.x + hi.x), dy = p.y - 0.5f * (lo.y + hi.y), dz = p.z - 0.5f * (lo.z + hi.z);
        reach2 = std::max(reach2, dx * dx + dy * dy + dz * dz);
    }
    SimplifyRules rules;
    rules.tolerance = band_tolerance(from_m, std::sqrt(reach2));
    rules.options = meshopt_SimplifyErrorAbsolute | meshopt_SimplifyLockBorder;

    SimplifiedBody out;
    for (std::uint32_t i = 0; i < near.submeshes.size(); ++i) {
        const model::MeshSubmesh& sm = near.submeshes[i];
        if (sm.index_count == 0) continue;
        s.window.assign(near.indices.begin() + sm.first_index, near.indices.begin() + sm.first_index + sm.index_count);
        const auto [first, last] = std::ranges::minmax(s.window);
        for (std::uint32_t& v : s.window) v -= first;
        s.simplified.resize(sm.index_count);
        const auto target = static_cast<std::size_t>(std::llround(double(sm.index_count / 3) * ratio)) * 3;
        const std::size_t kept = simplify_draw(s, s.positions.data() + std::size_t{first} * 3, steer.data() + first * kSteerFloats,
                                               std::size_t{last} - first + 1, target, rules);
        if (kept == 0) continue;
        out.body.submeshes.push_back({static_cast<std::uint32_t>(out.body.indices.size()), static_cast<std::uint32_t>(kept), sm.material});
        out.near_submesh.push_back(i);
        for (std::size_t k = 0; k < kept; ++k) out.body.indices.push_back(s.simplified[k] + first);
    }

    std::vector<std::uint32_t> renumbered(vertices, kNone);
    for (const std::uint32_t v : out.body.indices) renumbered[v] = 0;
    std::vector<std::uint32_t> source;
    for (std::uint32_t v = 0; v < vertices; ++v) {
        if (renumbered[v] == kNone) continue;
        renumbered[v] = static_cast<std::uint32_t>(source.size());
        source.push_back(v);
    }
    for (std::uint32_t& v : out.body.indices) v = renumbered[v];
    out.body.positions = gather(near.positions, source);
    if (normals) out.body.normals = gather(near.normals, source);
    if (near.tangents.size() == vertices) out.body.tangents = gather(near.tangents, source);
    if (uv0) out.body.uv0 = gather(near.uv0, source);
    if (uv1) out.body.uv1_lightmap = gather(near.uv1_lightmap, source);
    if (near.colors_rgba8.size() == vertices) out.body.colors_rgba8 = gather(near.colors_rgba8, source);
    out.near_vertex = std::move(source);
    return Result<SimplifiedBody>(std::move(out));
}

bool show_one_level(std::span<std::uint8_t> header, std::uint32_t level) {
    Result<std::vector<MeshTablePlacement>> tables = mesh_table_placements(header);
    if (!tables.has_value() || tables.value().size() != kSlotCount) return false;
    const MeshTablePlacement& tiers = tables.value()[kSlotLodTiers];
    std::uint32_t populated = 0;
    std::vector<std::size_t> hidden;
    for (std::size_t i = 0; i < tiers.count; ++i) {
        const std::size_t at = tiers.payload_offset + i * tiers.stride;
        std::uint32_t span = 0;
        std::memcpy(&span, header.data() + at + 4, 4);
        if (span == 0) continue;
        if (populated++ != level) hidden.push_back(at);
    }
    if (level >= populated) return false;
    for (const std::size_t at : hidden) {
        const std::uint32_t none[2] = {kEmptyTierFirstRow, 0};
        std::memcpy(header.data() + at, none, sizeof none);
    }
    return true;
}

std::vector<std::uint32_t> near_row_triangles(const MeshResource& root) {
    std::vector<std::uint32_t> out;
    for (const std::uint32_t r : root.rows_for_distance(0.0f)) {
        const bool known = r < root.meshes.size() && root.meshes[r].index_buffer < root.index_buffers.size();
        out.push_back(known ? root.index_buffers[root.meshes[r].index_buffer].index_count / 3 : 0);
    }
    return out;
}

KeepSet keep_all() { return {}; }

Result<KeepSet> keep_minus(const KeepSet& kept, std::span<const std::uint32_t> row_triangles, std::span<const TriangleRef> taken) {
    return combine(kept, row_triangles, taken, false);
}

Result<KeepSet> keep_only(const KeepSet& kept, std::span<const std::uint32_t> row_triangles, std::span<const TriangleRef> taken) {
    return combine(kept, row_triangles, taken, true);
}

std::optional<TriangleRef> root_triangle(const KeepSet& kept, std::span<const std::uint32_t> row_triangles, TriangleRef derived) {
    if (!kept.empty() && kept.size() != row_triangles.size()) return std::nullopt;
    // derive_model drops a near row only when it had triangles and keeps none of them.
    std::uint32_t alive = 0;
    for (std::uint32_t r = 0; r < row_triangles.size(); ++r) {
        std::uint64_t kept_here = row_triangles[r];
        if (!kept.empty()) {
            kept_here = 0;
            for (const model::KeptRange& range : kept[r]) kept_here += range.count;
        }
        if (row_triangles[r] > 0 && kept_here == 0) continue;
        if (alive++ != derived.row) continue;
        if (derived.triangle >= kept_here) return std::nullopt;
        if (kept.empty()) return TriangleRef{r, derived.triangle};
        std::uint32_t skip = derived.triangle;
        for (const model::KeptRange& range : kept[r]) {
            if (skip < range.count) return TriangleRef{r, range.first + skip};
            skip -= range.count;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

Result<SplitPlan> plan_split(std::span<const std::uint32_t> indices, std::span<const std::uint8_t> taken) {
    if (indices.size() % 3 != 0 || taken.size() != indices.size() / 3) {
        return refuse<SplitPlan>("MESH.SPLIT.TAKEN", "a split needs one taken flag per triangle (" + std::to_string(taken.size()) + " flags, "
                                                         + std::to_string(indices.size() / 3) + " triangles)", "MeshBody");
    }
    std::uint32_t vertex_bound = 0;
    for (const std::uint32_t v : indices) vertex_bound = std::max(vertex_bound, v + 1);
    std::vector<std::uint32_t> rest_new(vertex_bound, kNone);
    std::vector<std::uint32_t> piece_new(vertex_bound, kNone);
    SplitPlan plan;
    for (std::size_t t = 0; t < taken.size(); ++t) {
        SplitSide& side = taken[t] ? plan.piece : plan.rest;
        std::vector<std::uint32_t>& renumber = taken[t] ? piece_new : rest_new;
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t v = indices[t * 3 + k];
            if (renumber[v] == kNone) {
                renumber[v] = static_cast<std::uint32_t>(side.remap.size());
                side.remap.push_back(v);
            }
            side.indices.push_back(renumber[v]);
        }
    }
    return Result<SplitPlan>(std::move(plan));
}

Result<BodySplit> split_mesh_body(const model::MeshBody& body, std::span<const std::uint8_t> taken) {
    const std::size_t vertices = body.positions.size();
    for (const std::uint32_t v : body.indices) {
        if (v >= vertices) {
            return refuse<BodySplit>("MESH.SPLIT.INDEX_RANGE", "the mesh indexes vertex " + std::to_string(v) + " of " + std::to_string(vertices), "MeshBody");
        }
    }
    const std::pair<std::size_t, const char*> arrays[] = {{body.normals.size(), "normals"}, {body.tangents.size(), "tangents"},
                                                          {body.uv0.size(), "uv0"}, {body.uv1_lightmap.size(), "uv1_lightmap"},
                                                          {body.colors_rgba8.size(), "colors_rgba8"}};
    for (const auto& [size, name] : arrays) {
        if (size != 0 && size != vertices) {
            return refuse<BodySplit>("MESH.SPLIT.ATTRIBUTE_COUNT", std::string(name) + " holds " + std::to_string(size) + " entries for "
                                                                       + std::to_string(vertices) + " vertices", "MeshBody");
        }
    }
    for (const model::MeshSubmesh& sm : body.submeshes) {
        if (sm.first_index % 3 != 0 || sm.index_count % 3 != 0 || std::uint64_t{sm.first_index} + sm.index_count > body.indices.size()) {
            return refuse<BodySplit>("MESH.SPLIT.SUBMESH_RANGE", "a submesh is not a whole-triangle range of the index list", "MeshBody");
        }
    }
    Result<SplitPlan> planned = plan_split(body.indices, taken);
    if (!planned.has_value()) return Result<BodySplit>(std::vector<Diagnostic>(planned.diagnostics().begin(), planned.diagnostics().end()));
    SplitPlan& plan = planned.value();
    if (plan.rest.indices.empty() || plan.piece.indices.empty()) {
        return refuse<BodySplit>("MESH.SPLIT.EMPTY_SIDE", "a split must leave triangles on both sides", "MeshBody");
    }

    auto make_side = [&](SplitSide& side, bool piece) {
        model::MeshBody part;
        part.positions = gather(body.positions, side.remap);
        part.normals = gather(body.normals, side.remap);
        part.tangents = gather(body.tangents, side.remap);
        part.uv0 = gather(body.uv0, side.remap);
        part.uv1_lightmap = gather(body.uv1_lightmap, side.remap);
        part.colors_rgba8 = gather(body.colors_rgba8, side.remap);
        part.indices = std::move(side.indices);
        std::vector<std::uint32_t> before(taken.size() + 1, 0);
        for (std::size_t t = 0; t < taken.size(); ++t) before[t + 1] = before[t] + ((taken[t] != 0) == piece ? 1u : 0u);
        for (const model::MeshSubmesh& sm : body.submeshes) {
            const std::uint32_t first = before[sm.first_index / 3];
            const std::uint32_t count = before[(sm.first_index + sm.index_count) / 3] - first;
            if (count > 0) part.submeshes.push_back({first * 3, count * 3, sm.material});
        }
        part.split_root = body.split_root;
        part.geometry_cut = true;
        return part;
    };
    BodySplit split;
    split.rest = make_side(plan.rest, false);
    split.piece = make_side(plan.piece, true);
    split.rest_remap = std::move(plan.rest.remap);
    split.piece_remap = std::move(plan.piece.remap);
    return Result<BodySplit>(std::move(split));
}

}  // namespace echo::codecs
