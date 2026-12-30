#include <echo/codecs/model_conform.hpp>

#include <echo/codecs/mesh_resource.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <string>

namespace echo::codecs {

// Must-fail switches for mesh_encoder_tests (D3B-FIX12); the frozen header does not carry them.
extern bool g_mutant_loaded_reconverts;   // convert_model treats a loading header as refused (re-converts it)
extern bool g_mutant_row_slot_zero;       // T2 maps an out-of-range row material to slot 0

namespace {

struct MeshFlagClass {
    std::uint64_t signature;
    std::uint32_t dynamic;
    std::uint32_t lightmapped;
    std::uint32_t class_words_hash;
    std::uint32_t flags;
    std::uint32_t rows;
    std::uint32_t models;
};

#include "stock_mesh_flag_classes.inc"

constexpr std::size_t kSlotMeshes = 0;
constexpr std::size_t kSlotDraws = 1;
constexpr std::size_t kSlotVertexBuffers = 2;
constexpr std::size_t kSlotShaderSets = 11;

constexpr std::size_t kMeshVertexBuffer = 24;
constexpr std::size_t kMeshFlags = 100;
constexpr std::size_t kMeshClassWords = 128;
constexpr std::size_t kMeshClassWordsBytes = 24;   // +128..+151
constexpr std::size_t kVertexFormatBytes = 296;
constexpr std::size_t kDrawClassWord = 84;
constexpr std::size_t kLightMapOffset = 864;
constexpr std::size_t kDynamicClassOffset = 880;
constexpr std::size_t kShaderSetRowSymbol = 8;
constexpr std::size_t kShaderSetRowElement = 16;
constexpr std::size_t kShaderSetRowMaterial = 20;
constexpr std::size_t kShaderSetRowStride = 24;

// The words mesh_image_from_body writes for a DynamicInstancing row (mesh_encoder.cpp kDynamicMeshFlags,
// kDynamicDrawClassWords) and for an imported static row (kImportedMeshFlags).
constexpr std::uint32_t kMovableMeshFlags = 0x40809;
constexpr std::uint32_t kMovableDrawWord = 0x3008;
constexpr std::uint32_t kImportedMeshFlags = 0x40821;
constexpr std::uint32_t kMinSupportModels = 5;

using Placements = std::vector<MeshTablePlacement>;

std::uint32_t rd32(std::span<const std::uint8_t> b, std::size_t o) {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + o, 4);
    return v;
}
std::uint64_t rd64(std::span<const std::uint8_t> b, std::size_t o) {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data() + o, 8);
    return v;
}
void wr32(std::vector<std::uint8_t>& b, std::size_t o, std::uint32_t v) { std::memcpy(b.data() + o, &v, 4); }
void wr64(std::vector<std::uint8_t>& b, std::size_t o, std::uint64_t v) { std::memcpy(b.data() + o, &v, 8); }

std::string hex(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%llX", static_cast<unsigned long long>(v));
    return buf;
}

template <class T>
Result<T> refuse(const char* code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = code;
    d.message = std::move(message);
    d.subject = "CGInstancedModelResourceWin10";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

std::string first_code(std::span<const Diagnostic> diags) {
    return diags.empty() ? std::string("no diagnostic") : diags.front().code + " (" + diags.front().message + ")";
}

std::uint32_t class_words_hash(std::span<const std::uint8_t> header, std::size_t mesh_row) {
    std::uint32_t h = 0x811C9DC5u;
    for (std::size_t i = 0; i < kMeshClassWordsBytes; ++i) {
        h ^= header[mesh_row + kMeshClassWords + i];
        h *= 0x01000193u;
    }
    return h;
}

struct RowClass {
    std::uint64_t signature{};
    std::uint32_t dynamic{};
    std::uint32_t lightmapped{};
    std::uint32_t class_words_hash{};
};

RowClass row_class(std::span<const std::uint8_t> header, const Placements& t, std::size_t mesh) {
    const std::size_t row = t[kSlotMeshes].payload_offset + mesh * t[kSlotMeshes].stride;
    RowClass c;
    const std::uint32_t vb = rd32(header, row + kMeshVertexBuffer);
    if (vb < t[kSlotVertexBuffers].count) {
        const std::size_t format = t[kSlotVertexBuffers].payload_offset + vb * t[kSlotVertexBuffers].stride;
        c.signature = vertex_format_signature(header.subspan(format, kVertexFormatBytes));
    }
    c.dynamic = rd32(header, kDynamicClassOffset) == 1 ? 1u : 0u;
    c.lightmapped = rd64(header, kLightMapOffset) != kModelNoLightMap ? 1u : 0u;
    c.class_words_hash = class_words_hash(header, row);
    return c;
}

const MeshFlagClass* supported_class(const RowClass& c, std::uint32_t flags) {
    for (const MeshFlagClass& k : kStockMeshFlagClasses) {
        if (k.signature == c.signature && k.dynamic == c.dynamic && k.lightmapped == c.lightmapped
            && k.class_words_hash == c.class_words_hash && k.flags == flags && k.models >= kMinSupportModels) {
            return &k;
        }
    }
    return nullptr;
}

// Kept Quest bits first, then the fewest added bits, then the widest support.
std::optional<std::uint32_t> nearest_static_word(const RowClass& c, std::uint32_t quest) {
    const MeshFlagClass* best = nullptr;
    auto score = [quest](const MeshFlagClass& k) {
        return std::pair{std::popcount(k.flags & quest), -std::popcount(k.flags & ~quest)};
    };
    for (const MeshFlagClass& k : kStockMeshFlagClasses) {
        if (k.signature != c.signature || k.dynamic != c.dynamic || k.lightmapped != c.lightmapped
            || k.class_words_hash != c.class_words_hash || k.models < kMinSupportModels) {
            continue;
        }
        if (best == nullptr || score(k) > score(*best) || (score(k) == score(*best) && k.models > best->models)) best = &k;
    }
    if (best == nullptr) return std::nullopt;
    return best->flags;
}

bool stock_mesh_flag(std::uint32_t v) {
    for (const StockRowWordSet& set : stock_row_word_sets()) {
        if (set.slot == kSlotMeshes && set.offset == kMeshFlags) return std::binary_search(set.values.begin(), set.values.end(), v);
    }
    return false;
}

ModelConversion unchanged(const ModelConformInput& in, const ModelLoadFacts& facts, std::string why) {
    ModelConversion out;
    out.tier = ModelTier::FlagRewrite;
    out.files.header.assign(in.header.begin(), in.header.end());
    out.files.gpu.assign(in.gpu.begin(), in.gpu.end());
    out.material_names = facts.materials;
    out.lost = "nothing changed: " + std::move(why);
    return out;
}

// A header that already loads never leaves T1: a word with no supported replacement is kept and named.
std::optional<ModelConversion> flag_rewrite(const ModelConformInput& in, const Placements& t, const ModelLoadFacts* already_loads) {
    if (in.dynamic && !in.movable_row) return std::nullopt;
    std::vector<std::uint8_t> header(in.header.begin(), in.header.end());
    ModelConversion out;
    out.tier = ModelTier::FlagRewrite;
    std::string kept;
    bool movable_words = in.dynamic;
    if (in.dynamic) {
        for (std::size_t m = 0; m < t[kSlotMeshes].count; ++m) {
            const RowClass c = row_class(header, t, m);
            movable_words = movable_words && c.dynamic == 1 && c.lightmapped == 0 && supported_class(c, kMovableMeshFlags) != nullptr;
        }
        for (std::size_t d = 0; d < t[kSlotDraws].count; ++d) {
            movable_words = movable_words && rd32(header, t[kSlotDraws].payload_offset + d * t[kSlotDraws].stride + kDrawClassWord) == kMovableDrawWord;
        }
        if (!movable_words) {
            if (!already_loads) return std::nullopt;
            kept += "the mesh flags and draw words are kept as they load (not every row has a supported movable class with draw word "
                    + hex(kMovableDrawWord) + "); ";
        }
    }
    bool first = true;
    for (std::size_t m = 0; m < t[kSlotMeshes].count; ++m) {
        const std::size_t row = t[kSlotMeshes].payload_offset + m * t[kSlotMeshes].stride;
        const std::uint32_t from = rd32(header, row + kMeshFlags);
        std::uint32_t to = from;
        if (movable_words) {
            to = kMovableMeshFlags;
        } else if (!in.dynamic && !stock_mesh_flag(from)) {
            if (g_mutant_mesh_flags_modal) {
                to = kImportedMeshFlags;
            } else {
                const std::optional<std::uint32_t> word = nearest_static_word(row_class(header, t, m), from);
                if (!word && !already_loads) return std::nullopt;
                if (!word) kept += "mesh row " + std::to_string(m) + " flags " + hex(from) + " kept as they load (no supported stock word); ";
                else to = *word;
            }
        }
        if (to == from) continue;
        wr32(header, row + kMeshFlags, to);
        if (first) {
            out.from_flags = from;
            out.to_flags = to;
            first = false;
        }
        out.lost += "mesh row " + std::to_string(m) + " flags " + hex(from) + " -> " + hex(to) + " (kept " + hex(from & to)
                    + ", dropped " + hex(from & ~to) + ", added " + hex(to & ~from) + "); ";
    }
    if (in.dynamic) {
        const Placements::value_type& ss = t[kSlotShaderSets];
        for (std::size_t r = 0; r < ss.count; ++r) {
            wr64(header, ss.payload_offset + r * ss.stride, in.movable_row->shaderset);
            wr32(header, ss.payload_offset + r * ss.stride + kShaderSetRowElement, in.movable_row->element);
        }
        out.rows_to_movable = true;
        out.lost += "every shaderset row now names the movable row " + hex(in.movable_row->shaderset) + "/"
                    + std::to_string(in.movable_row->element) + "; ";
    }
    Result<ModelLoadFacts> facts = model_load_facts(header);
    if (!facts.ok() || facts.value().shadersets != t[kSlotShaderSets].count) {
        if (!already_loads) return std::nullopt;
        return unchanged(in, *already_loads, "the header already loads and its rewrite would not ("
                                                 + (facts.ok() ? std::string("row count changed") : first_code(facts.diagnostics())) + ")");
    }
    out.material_names = facts.value().materials;
    out.files.header = std::move(header);
    out.files.gpu.assign(in.gpu.begin(), in.gpu.end());
    out.lost += kept;
    if (out.lost.empty()) out.lost = "nothing: the header already loads";
    else out.lost.resize(out.lost.size() - 2);   // the last "; "
    return out;
}

struct NearBody {
    DecodedModelBody            decoded;
    std::vector<std::uint32_t>  draw_shaderset;   // per submesh, the source draw's +44
    std::size_t                 shadersets{};
    std::vector<std::uint8_t>   shaderset_bytes;  // the source table, row by row
};

Result<NearBody> decode_near_body(std::span<const std::uint8_t> header, std::span<const std::uint8_t> gpu) {
    MeshResourceReader reader;
    std::string error;
    if (!reader.decode(header, gpu, error)) return refuse<NearBody>("MODEL.CONFORM.DECODE", error);
    Result<Placements> placed = mesh_table_placements(header);
    if (!placed.ok()) return refuse<NearBody>("MODEL.CONFORM.DECODE", first_code(placed.diagnostics()));
    const MeshResource& res = reader.resource();
    const MeshTablePlacement& ss = placed.value()[kSlotShaderSets];

    std::size_t first_row = 0, row_span = res.meshes.size(), populated = 0;
    for (const MeshLodTier& tier : res.lod_tiers) {
        if (tier.first_row == 0xFFFF) continue;
        if (populated++ == 0) {
            first_row = tier.first_row;
            row_span = tier.row_span;
        }
    }
    if (first_row + row_span > res.meshes.size()) {
        return refuse<NearBody>("MODEL.CONFORM.ROWS", "the near tier names rows past the mesh table");
    }

    NearBody out;
    out.shadersets = ss.count;
    out.shaderset_bytes.assign(header.begin() + static_cast<std::ptrdiff_t>(ss.payload_offset),
                               header.begin() + static_cast<std::ptrdiff_t>(ss.payload_offset + ss.count * ss.stride));
    out.decoded.material_names = res.material_names;
    model::MeshBody& body = out.decoded.body;

    // An attribute the format carries on only some near rows cannot be expressed per vertex; it is dropped and named.
    bool all_normals = true, all_tangents = true, all_uv0 = true, all_uv1 = true, all_colours = true;
    for (std::size_t row = first_row; row < first_row + row_span; ++row) {
        const std::uint32_t r = static_cast<std::uint32_t>(row);
        const std::size_t n = reader.positions(r).size() / 3;
        all_normals = all_normals && reader.normals(r).size() == n * 3;
        all_tangents = all_tangents && reader.tangents(r).size() == n * 4;
        all_uv0 = all_uv0 && reader.texcoords(r, 0).size() == n * 2;
        all_uv1 = all_uv1 && reader.texcoords(r, 1).size() == n * 2;
        all_colours = all_colours && reader.colours(r, 0).size() == n;
    }

    for (std::size_t row = first_row; row < first_row + row_span; ++row) {
        const std::uint32_t r = static_cast<std::uint32_t>(row);
        const std::vector<float> pos = reader.positions(r);
        const std::size_t n = pos.size() / 3;
        const std::uint32_t base = static_cast<std::uint32_t>(body.positions.size());
        const std::uint32_t index_base = static_cast<std::uint32_t>(body.indices.size());
        for (std::size_t i = 0; i < n; ++i) body.positions.push_back(Vec3{pos[3 * i], pos[3 * i + 1], pos[3 * i + 2]});
        if (all_normals) {
            const std::vector<float> v = reader.normals(r);
            for (std::size_t i = 0; i < n; ++i) body.normals.push_back(Vec3{v[3 * i], v[3 * i + 1], v[3 * i + 2]});
        }
        if (all_tangents) {
            const std::vector<float> v = reader.tangents(r);
            for (std::size_t i = 0; i < n; ++i) body.tangents.push_back(Vec4{v[4 * i], v[4 * i + 1], v[4 * i + 2], v[4 * i + 3]});
        }
        if (all_uv0) {
            const std::vector<float> v = reader.texcoords(r, 0);
            for (std::size_t i = 0; i < n; ++i) body.uv0.push_back(Vec2{v[2 * i], v[2 * i + 1]});
        }
        if (all_uv1) {
            const std::vector<float> v = reader.texcoords(r, 1);
            for (std::size_t i = 0; i < n; ++i) body.uv1_lightmap.push_back(Vec2{v[2 * i], v[2 * i + 1]});
        }
        if (all_colours) {
            const std::vector<std::uint32_t> v = reader.colours(r, 0);
            body.colors_rgba8.insert(body.colors_rgba8.end(), v.begin(), v.end());
        }
        // Indices address the row's own vertex buffer from its start (92/92 Quest and 3,666/3,666 PC draws with
        // first_vertex > 0), so the running vertex base is the only rebase.
        const std::vector<std::uint32_t> idx = reader.indices(r);
        for (std::uint32_t i : idx) body.indices.push_back(i + base);
        const MeshRow& mr = res.meshes[row];
        for (std::uint32_t d = mr.draw_first; d < mr.draw_first + mr.draw_count; ++d) {
            if (d >= res.draws.size()) return refuse<NearBody>("MODEL.CONFORM.ROWS", "mesh row " + std::to_string(row) + " names draws past the table");
            const MeshDraw& draw = res.draws[d];
            if (std::uint64_t{draw.first_index} + draw.index_count > idx.size()
                || std::uint64_t{draw.first_vertex} + draw.vertex_count > n) {
                return refuse<NearBody>("MODEL.CONFORM.ROWS", "draw " + std::to_string(d) + " leaves its mesh row " + std::to_string(row));
            }
            if (draw.material_index >= res.material_names.size()) {
                return refuse<NearBody>("MODEL.CONFORM.ROWS", "draw " + std::to_string(d) + " names material " + std::to_string(draw.material_index)
                                                                  + " of " + std::to_string(res.material_names.size()));
            }
            if (draw.shaderset_index >= ss.count) {
                return refuse<NearBody>("MODEL.CONFORM.ROWS", "draw " + std::to_string(d) + " names shaderset row "
                                                                  + std::to_string(draw.shaderset_index) + " of " + std::to_string(ss.count));
            }
            body.submeshes.push_back(model::MeshSubmesh{index_base + draw.first_index, draw.index_count, {}});
            out.decoded.submesh_material_index.push_back(draw.material_index);
            out.draw_shaderset.push_back(draw.shaderset_index);
            if (g_mutant_body_first_draw_only) break;
        }
        if (g_mutant_body_first_draw_only) break;
    }

    std::string& lost = out.decoded.lost;
    if (populated > 1) {
        const std::size_t far_rows = res.meshes.size() - row_span;
        lost += std::to_string(populated - 1) + " LOD tier(s) past the near tier (" + std::to_string(far_rows) + " mesh rows); ";
    }
    if (!all_normals) lost += "normals (not on every near row); ";
    if (!all_tangents) lost += "tangents (not on every near row); ";
    if (!all_uv0) lost += "uv0 (not on every near row); ";
    if (!all_uv1) lost += "uv1 (not on every near row); ";
    if (!all_colours) lost += "colour0 (not on every near row); ";
    lost += "vertex sets past uv0/uv1/colour0 and the header's residue words";
    return Result<NearBody>(std::move(out));
}

Result<ModelConversion> reauthor(const ModelConformInput& in, NearBody near) {
    std::vector<std::uint64_t> materials = near.decoded.material_names;
    const std::size_t rows = near.shadersets;
    // Per shaderset row, the material slot it draws with.
    std::vector<std::uint32_t> row_slot(rows, 0);
    std::vector<std::uint32_t> submesh_slot = near.decoded.submesh_material_index;
    if (in.row_materials.empty()) {
        for (std::size_t r = 0; r < rows; ++r) {
            const std::uint32_t own = rd32(near.shaderset_bytes, r * kShaderSetRowStride + kShaderSetRowMaterial);
            if (own >= materials.size() && !g_mutant_row_slot_zero) {
                return refuse<ModelConversion>("MODEL.CONFORM.ROWS", "shaderset row " + std::to_string(r) + " names material " + std::to_string(own)
                                                                         + " of " + std::to_string(materials.size()));
            }
            row_slot[r] = own < materials.size() ? own : 0;
        }
    } else {
        if (in.row_materials.size() != rows) {
            return refuse<ModelConversion>("MODEL.CONFORM.ROWS", std::to_string(in.row_materials.size()) + " row materials for "
                                                                     + std::to_string(rows) + " shaderset rows");
        }
        for (std::size_t r = 0; r < rows; ++r) {
            auto it = std::find(materials.begin(), materials.end(), in.row_materials[r]);
            if (it == materials.end()) it = materials.insert(materials.end(), in.row_materials[r]);
            row_slot[r] = static_cast<std::uint32_t>(it - materials.begin());
        }
        for (std::size_t i = 0; i < submesh_slot.size(); ++i) submesh_slot[i] = row_slot[near.draw_shaderset[i]];
    }
    if (materials.empty()) return refuse<ModelConversion>("MODEL.CONFORM.ROWS", "the model names no material");

    const DynamicInstancing* movable = in.dynamic && in.movable_row ? &*in.movable_row : nullptr;
    if (in.dynamic && movable == nullptr) return refuse<ModelConversion>("MODEL.CONFORM.MOVABLE_ROW", "a dynamic model needs the caller's movable row");
    Result<MeshImage> image = mesh_image_from_body(near.decoded.body, materials, submesh_slot, movable);
    if (!image.ok()) return Result<ModelConversion>(std::vector<Diagnostic>(image.diagnostics().begin(), image.diagnostics().end()));
    MeshImage& img = image.value();

    // The encoder writes one shaderset row per draw. The level's static-instance run counts the source's rows,
    // and its draws share rows through +44, so the source's row table and each draw's row are restored.
    std::vector<std::uint8_t>& table = img.raw_tables[kSlotShaderSets];
    table.assign(rows * kShaderSetRowStride, 0);
    for (std::size_t r = 0; r < rows; ++r) {
        const std::size_t o = r * kShaderSetRowStride;
        // A static row's +0/+16 come from the level's override at load, and the source's would name a Quest shaderset.
        const std::uint64_t symbol = movable ? movable->shaderset : 0;
        const std::uint32_t element = movable ? movable->element : 0;
        std::memcpy(table.data() + o, &symbol, 8);
        std::memcpy(table.data() + o + kShaderSetRowSymbol, &materials[row_slot[r]], 8);
        std::memcpy(table.data() + o + kShaderSetRowElement, &element, 4);
        std::memcpy(table.data() + o + kShaderSetRowMaterial, &row_slot[r], 4);
    }
    for (std::size_t d = 0; d < img.resource.draws.size(); ++d) img.resource.draws[d].shaderset_index = near.draw_shaderset[d];
    MeshTableMeta& meta = img.tables[kSlotShaderSets];
    meta.count = rows;
    meta.capacity = rows;
    meta.size = rows * kShaderSetRowStride;

    Result<MeshBlobPair> files = author_mesh_resource(img);
    if (!files.ok()) return Result<ModelConversion>(std::vector<Diagnostic>(files.diagnostics().begin(), files.diagnostics().end()));
    Result<ModelLoadFacts> facts = model_load_facts(files.value().header);
    if (!facts.ok()) return Result<ModelConversion>(std::vector<Diagnostic>(facts.diagnostics().begin(), facts.diagnostics().end()));
    if (facts.value().shadersets != rows) {
        return refuse<ModelConversion>("MODEL.CONFORM.ROWS", "the re-authored model has " + std::to_string(facts.value().shadersets)
                                                                 + " shaderset rows for the source's " + std::to_string(rows));
    }
    ModelConversion out;
    out.tier = ModelTier::Reauthor;
    out.files = std::move(files.value());
    out.material_names = std::move(materials);
    out.lost = std::to_string(near.decoded.body.positions.size()) + " vertices and " + std::to_string(near.draw_shaderset.size())
               + " draws on " + std::to_string(rows) + " shaderset rows kept; dropped: " + near.decoded.lost;
    if (rd64(in.header, kLightMapOffset) != kModelNoLightMap) out.lost += "; the model's own lightmap " + hex(rd64(in.header, kLightMapOffset));
    return Result<ModelConversion>(std::move(out));
}

void append_box(model::MeshBody& body, const float lo[3], const float hi[3]) {
    struct Face { int axis; float sign; };
    constexpr Face faces[6] = {{0, 1.f}, {0, -1.f}, {1, 1.f}, {1, -1.f}, {2, 1.f}, {2, -1.f}};
    for (const Face& f : faces) {
        const int u = (f.axis + 1) % 3, v = (f.axis + 2) % 3;
        const std::uint32_t base = static_cast<std::uint32_t>(body.positions.size());
        for (int corner = 0; corner < 4; ++corner) {
            const int cu = corner & 1, cv = corner >> 1;
            float p[3];
            p[f.axis] = f.sign > 0 ? hi[f.axis] : lo[f.axis];
            p[u] = cu ? hi[u] : lo[u];
            p[v] = cv ? hi[v] : lo[v];
            float n[3] = {0, 0, 0};
            n[f.axis] = f.sign;
            float t[3] = {0, 0, 0};
            t[u] = 1.f;
            body.positions.push_back(Vec3{p[0], p[1], p[2]});
            body.normals.push_back(Vec3{n[0], n[1], n[2]});
            body.tangents.push_back(Vec4{t[0], t[1], t[2], 1.f});
            body.uv0.push_back(Vec2{static_cast<float>(cu), static_cast<float>(cv)});
            body.uv1_lightmap.push_back(Vec2{static_cast<float>(cu), static_cast<float>(cv)});
        }
        // Counter-clockwise seen from outside: (u, v, axis) is right-handed, flipped on the negative face.
        const std::uint32_t a = base, b = base + 1, c = base + 2, d = base + 3;
        const std::uint32_t tri[6] = {a, b, d, a, d, c};
        const std::uint32_t flip[6] = {a, d, b, a, c, d};
        for (std::uint32_t i : f.sign > 0 ? tri : flip) body.indices.push_back(i);
    }
}

Result<ModelConversion> stand_in(const ModelConformInput& in, const std::string& reason) {
    if (g_mutant_stand_in_off) return refuse<ModelConversion>("MODEL.CONFORM.STAND_IN", "stand-ins are off");

    std::size_t rows = in.fallback_rows;
    std::string notes;
    std::size_t unnamed = 0;
    std::vector<std::uint64_t> materials;
    std::vector<std::uint32_t> row_slot;
    std::vector<std::array<float, 6>> bounds;
    MeshResourceReader reader;
    std::string error;
    Result<Placements> placed = mesh_table_placements(in.header);
    const bool walks = placed.ok() && reader.decode_header(in.header, error);
    if (walks) {
        const Placements& t = placed.value();
        const MeshResource& res = reader.resource();
        rows = t[kSlotShaderSets].count;
        materials = res.material_names;
        for (std::size_t r = 0; r < rows; ++r) {
            const std::uint32_t own = rd32(in.header, t[kSlotShaderSets].payload_offset + r * t[kSlotShaderSets].stride + kShaderSetRowMaterial);
            row_slot.push_back(own);
            std::array<float, 6> box{-0.5f, -0.5f, -0.5f, 0.5f, 0.5f, 0.5f};
            for (const MeshRow& m : res.meshes) {
                bool draws_row = false;
                for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count && d < res.draws.size(); ++d) draws_row |= res.draws[d].shaderset_index == r;
                if (!draws_row || !(m.aabb_min[0] <= m.aabb_max[0] && m.aabb_min[1] <= m.aabb_max[1] && m.aabb_min[2] <= m.aabb_max[2])) continue;
                box = {m.aabb_min[0], m.aabb_min[1], m.aabb_min[2], m.aabb_max[0], m.aabb_max[1], m.aabb_max[2]};
                break;
            }
            bounds.push_back(box);
        }
    } else {
        for (std::size_t r = 0; r < rows; ++r) {
            unnamed += r >= in.fallback_materials.size();
            const std::uint64_t name = r < in.fallback_materials.size() ? in.fallback_materials[r] : 0;
            auto it = std::find(materials.begin(), materials.end(), name);
            if (it == materials.end()) it = materials.insert(materials.end(), name);
            row_slot.push_back(static_cast<std::uint32_t>(it - materials.begin()));
            bounds.push_back({-0.5f, -0.5f, -0.5f, 0.5f, 0.5f, 0.5f});
        }
    }
    if (!in.row_materials.empty() && in.row_materials.size() == rows) {
        for (std::size_t r = 0; r < rows; ++r) {
            auto it = std::find(materials.begin(), materials.end(), in.row_materials[r]);
            if (it == materials.end()) it = materials.insert(materials.end(), in.row_materials[r]);
            row_slot[r] = static_cast<std::uint32_t>(it - materials.begin());
        }
        unnamed = 0;
    } else if (!in.row_materials.empty()) {
        notes += "the stage's " + std::to_string(in.row_materials.size()) + " row materials are not applied (the stand-in has "
                 + std::to_string(rows) + " rows); ";
    }
    if (unnamed > 0) {
        notes += std::to_string(unnamed) + " row(s) past the caller's " + std::to_string(in.fallback_materials.size())
                 + " fallback material(s) draw material symbol 0; ";
    }
    if (rows == 0) return refuse<ModelConversion>("MODEL.CONFORM.STAND_IN", "the model has no shaderset row to stand in for");
    for (std::size_t r = 0; r < row_slot.size(); ++r) {
        if (row_slot[r] >= materials.size()) {
            return refuse<ModelConversion>("MODEL.CONFORM.STAND_IN", "shaderset row " + std::to_string(r) + " names material "
                                                                         + std::to_string(row_slot[r]) + " of " + std::to_string(materials.size()));
        }
    }
    if (g_mutant_stand_in_one_row) rows = 1;

    model::MeshBody body;
    for (std::size_t r = 0; r < rows; ++r) {
        const std::uint32_t first = static_cast<std::uint32_t>(body.indices.size());
        append_box(body, bounds[r].data(), bounds[r].data() + 3);
        body.submeshes.push_back(model::MeshSubmesh{first, static_cast<std::uint32_t>(body.indices.size()) - first, {}});
    }
    row_slot.resize(rows);
    const DynamicInstancing* movable = in.dynamic && in.movable_row ? &*in.movable_row : nullptr;
    if (in.dynamic && movable == nullptr) return refuse<ModelConversion>("MODEL.CONFORM.MOVABLE_ROW", "a dynamic model needs the caller's movable row");
    Result<MeshImage> image = mesh_image_from_body(body, materials, row_slot, movable);
    if (!image.ok()) return Result<ModelConversion>(std::vector<Diagnostic>(image.diagnostics().begin(), image.diagnostics().end()));
    Result<MeshBlobPair> files = author_mesh_resource(image.value());
    if (!files.ok()) return Result<ModelConversion>(std::vector<Diagnostic>(files.diagnostics().begin(), files.diagnostics().end()));
    Result<ModelLoadFacts> facts = model_load_facts(files.value().header);
    if (!facts.ok()) return Result<ModelConversion>(std::vector<Diagnostic>(facts.diagnostics().begin(), facts.diagnostics().end()));

    ModelConversion out;
    out.tier = ModelTier::StandIn;
    out.files = std::move(files.value());
    out.material_names = std::move(materials);
    out.lost = notes + "every vertex: " + std::to_string(rows) + " box(es), one per shaderset row at its mesh bounds, keep the row count and each row's "
               "material (" + reason + ")";
    return Result<ModelConversion>(std::move(out));
}

}  // namespace

bool g_mutant_loaded_reconverts = false;
bool g_mutant_row_slot_zero = false;

Result<DecodedModelBody> mesh_body_from_resource(std::span<const std::uint8_t> header, std::span<const std::uint8_t> gpu) {
    Result<NearBody> near = decode_near_body(header, gpu);
    if (!near.ok()) return Result<DecodedModelBody>(std::vector<Diagnostic>(near.diagnostics().begin(), near.diagnostics().end()));
    if (near.value().decoded.body.submeshes.size() != near.value().shadersets) {
        return refuse<DecodedModelBody>("MODEL.CONFORM.ROWS", std::to_string(near.value().decoded.body.submeshes.size()) + " near-tier draws for "
                                                                  + std::to_string(near.value().shadersets) + " shaderset rows");
    }
    return Result<DecodedModelBody>(std::move(near.value().decoded));
}

Result<ModelConversion> convert_model(const ModelConformInput& in) {
    if (g_mutant_no_model_convert) {
        ModelConversion same;
        same.tier = ModelTier::FlagRewrite;
        same.files.header.assign(in.header.begin(), in.header.end());
        same.files.gpu.assign(in.gpu.begin(), in.gpu.end());
        return Result<ModelConversion>(std::move(same));
    }
    if (in.dynamic && !in.movable_row) {
        return refuse<ModelConversion>("MODEL.CONFORM.MOVABLE_ROW", "a dynamic model needs the caller's movable row (lit_movable_source found none)");
    }
    // A header that already loads drew on PC before: only T1, or the stage's explicit row split at T2, may touch it.
    const Result<ModelLoadFacts> facts = model_load_facts(in.header);
    const ModelLoadFacts* already_loads = facts.ok() && !g_mutant_loaded_reconverts ? &facts.value() : nullptr;
    std::string why_not_t1 = "row materials split a material index";
    if (in.row_materials.empty()) {
        Result<Placements> placed = mesh_table_placements(in.header);
        if (placed.ok()) {
            if (std::optional<ModelConversion> t1 = flag_rewrite(in, placed.value(), already_loads)) return Result<ModelConversion>(std::move(*t1));
            why_not_t1 = facts.ok() ? "no supported stock flag word" : "T1 does not apply (the loader refuses " + first_code(facts.diagnostics()) + ")";
        } else {
            why_not_t1 = "the header does not walk: " + first_code(placed.diagnostics());
        }
        if (already_loads) return Result<ModelConversion>(unchanged(in, *already_loads, "the header already loads; " + why_not_t1));
    }
    std::string t2_refusal;
    Result<NearBody> near = decode_near_body(in.header, in.gpu);
    if (near.ok()) {
        Result<ModelConversion> t2 = reauthor(in, std::move(near.value()));
        if (t2.ok()) {
            t2.value().lost = why_not_t1 + "; " + t2.value().lost;
            return t2;
        }
        t2_refusal = "T2 refused " + first_code(t2.diagnostics());
    } else {
        t2_refusal = "the pair does not decode: " + first_code(near.diagnostics());
    }
    if (already_loads) {
        return Result<ModelConversion>(unchanged(in, *already_loads, "the stage's row materials are not applied (" + t2_refusal
                                                                       + "), and the header already loads, so it is kept rather than boxed"));
    }
    return stand_in(in, why_not_t1 + "; " + t2_refusal);
}

std::uint64_t vertex_format_signature(std::span<const std::uint8_t> format_bytes) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::uint8_t b : format_bytes) {
        h ^= b;
        h *= 0x100000001B3ull;
    }
    return h;
}

}  // namespace echo::codecs
