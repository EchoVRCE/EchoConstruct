#include <echo/codecs/backdrop_materials.hpp>

#include <algorithm>
#include <cstring>
#include <map>

namespace echo::codecs {
namespace {

constexpr std::size_t kStrideDraw = 112;   // CGRenderParams
constexpr std::size_t kDrawMaterial = 40;
constexpr std::size_t kDrawInstance = 44;
constexpr std::size_t kDrawIndexCount = 80;
constexpr std::size_t kDrawExtra = 48;
constexpr std::size_t kStrideMesh = 152;   // CGMeshData
constexpr std::size_t kMeshLightmapPage = 132;
constexpr std::size_t kMeshLightmapSet = 136;

SceneRecord<24> instance_row(u64 shaderset, u64 material, u32 element, u32 material_row) {
    SceneRecord<24> row{};
    std::memcpy(row.data(), &shaderset, 8);
    std::memcpy(row.data() + 8, &material, 8);
    std::memcpy(row.data() + 16, &element, 4);
    std::memcpy(row.data() + 20, &material_row, 4);
    return row;
}

void put_u32(std::vector<std::uint8_t>& bytes, std::size_t at, u32 value) { std::memcpy(bytes.data() + at, &value, 4); }

model::BackdropSourceRow source_row(const SceneRecord<24>& record) {
    model::BackdropSourceRow row;
    std::memcpy(&row.shaderset, record.data(), 8);
    std::memcpy(&row.material, record.data() + 8, 8);
    std::memcpy(&row.element, record.data() + 16, 4);
    return row;
}

std::vector<model::BackdropMaterial> as_swaps(const model::BackdropSource& source) {
    std::vector<model::BackdropMaterial> swaps;
    swaps.reserve(source.rows.size());
    for (const model::BackdropSourceRow& row : source.rows) swaps.push_back({{}, row.material, row.shaderset, row.element});
    return swaps;
}

}  // namespace

std::optional<model::BackdropSource> capture_backdrop_source(std::string level, const MeshListResource& donor,
                                                             std::span<const u64> symbols, std::span<const SceneRecord<24>> records,
                                                             std::string& error) {
    model::BackdropSource out;
    out.level = std::move(level);
    out.mesh_rows = static_cast<u32>(donor.meshes.size());
    out.draws.reserve(donor.draws.size());
    std::map<model::BackdropSourceRow, u32> index_of;
    const auto row_index = [&](u32 record) {
        const model::BackdropSourceRow row = source_row(records[record]);
        const auto [at, fresh] = index_of.try_emplace(row, static_cast<u32>(out.rows.size()));
        if (fresh) out.rows.push_back(row);
        return at->second;
    };
    for (std::size_t d = 0; d < donor.draws.size(); ++d) {
        const MeshListDraw& draw = donor.draws[d];
        const auto where = " (draw " + std::to_string(d) + ")";
        if (draw.shaderset_index >= records.size() || draw.material_index >= symbols.size()) {
            error = out.level + "'s backdrop names a scene row its scene does not have" + where + ".";
            return std::nullopt;
        }
        std::array<u32, 5> slots{};
        slots[0] = row_index(draw.shaderset_index);
        if (out.rows[slots[0]].material != symbols[draw.material_index]) {
            error = out.level + "'s backdrop draws a material other than its scene row's" + where + ".";
            return std::nullopt;
        }
        for (std::size_t k = 0; k < 4; ++k) {
            const u32 extra = draw.shaderset_extra[k];
            if (extra == model::BackdropSource::kNoRow) {
                slots[k + 1] = model::BackdropSource::kNoRow;
                continue;
            }
            if (extra >= records.size()) {
                error = out.level + "'s backdrop names an extra scene row its scene does not have" + where + ".";
                return std::nullopt;
            }
            slots[k + 1] = row_index(extra);
        }
        out.draws.push_back(slots);
    }
    return out;
}

BackdropMaterialRows plan_backdrop_source_rows(std::span<const u64> symbols, std::span<const SceneRecord<24>> records,
                                               const model::BackdropSource& source) {
    return plan_backdrop_material_rows(symbols, records, as_swaps(source));
}

void add_backdrop_source_rows(SceneResource& scene, const model::BackdropSource& source) {
    if (source.level.empty()) return;
    BackdropMaterialRows plan = plan_backdrop_source_rows(scene.symbols_2832, scene.table_2888, source);
    scene.symbols_2832 = std::move(plan.symbols);
    scene.table_2888 = std::move(plan.records);
    if (!source.box_tree.empty()) {
        scene.box_tree.resize(source.box_tree.size() / sizeof(SceneBoxNode));
        std::memcpy(scene.box_tree.data(), source.box_tree.data(), scene.box_tree.size() * sizeof(SceneBoxNode));
    }
}

bool repoint_meshlist_draws(std::vector<std::uint8_t>& header, const MeshListResource& decoded, const model::BackdropSource& source,
                            const BackdropMaterialRows& plan) {
    if (decoded.meshes.size() != source.mesh_rows || decoded.draws.size() != source.draws.size() || plan.record_of.size() != source.rows.size()) {
        return false;
    }
    if (decoded.draws_offset + decoded.draws.size() * kStrideDraw > header.size()
        || decoded.meshes_offset + decoded.meshes.size() * kStrideMesh > header.size()) {
        return false;
    }
    for (std::size_t d = 0; d < source.draws.size(); ++d) {
        const std::array<u32, 5>& slots = source.draws[d];
        const std::size_t at = decoded.draws_offset + d * kStrideDraw;
        const u32 record = plan.record_of[slots[0]];
        u32 material_row = 0;
        std::memcpy(&material_row, plan.records[record].data() + 20, 4);
        put_u32(header, at + kDrawMaterial, material_row);
        put_u32(header, at + kDrawInstance, record);
        for (std::size_t k = 0; k < 4; ++k) {
            const u32 slot = slots[k + 1];
            put_u32(header, at + kDrawExtra + 4 * k, slot == model::BackdropSource::kNoRow ? slot : plan.record_of[slot]);
        }
    }
    for (std::size_t m = 0; m < decoded.meshes.size(); ++m) {
        const std::size_t at = decoded.meshes_offset + m * kStrideMesh;
        put_u32(header, at + kMeshLightmapPage, model::BackdropSource::kNoRow);
        put_u32(header, at + kMeshLightmapSet, model::BackdropSource::kNoRow);
    }
    return true;
}

BackdropMaterialRows plan_backdrop_material_rows(std::span<const u64> symbols, std::span<const SceneRecord<24>> records,
                                                 std::span<const model::BackdropMaterial> swaps) {
    BackdropMaterialRows plan{{symbols.begin(), symbols.end()}, {records.begin(), records.end()}, {}};
    plan.record_of.reserve(swaps.size());
    for (const model::BackdropMaterial& swap : swaps) {
        const auto named = std::find(plan.symbols.begin(), plan.symbols.end(), swap.material);
        const u32 material_row = static_cast<u32>(named - plan.symbols.begin());
        if (named == plan.symbols.end()) plan.symbols.push_back(swap.material);
        const SceneRecord<24> wanted = instance_row(swap.shaderset, swap.material, swap.element, material_row);
        const auto row = std::find(plan.records.begin(), plan.records.end(), wanted);
        plan.record_of.push_back(static_cast<u32>(row - plan.records.begin()));
        if (row == plan.records.end()) plan.records.push_back(wanted);
    }
    return plan;
}

void add_backdrop_material_rows(SceneResource& scene, std::span<const model::BackdropMaterial> swaps) {
    if (swaps.empty()) return;
    BackdropMaterialRows plan = plan_backdrop_material_rows(scene.symbols_2832, scene.table_2888, swaps);
    scene.symbols_2832 = std::move(plan.symbols);
    scene.table_2888 = std::move(plan.records);
}

std::vector<model::BackdropPiece> swap_meshlist_materials(std::vector<std::uint8_t>& header, const MeshListResource& decoded,
                                                          const BackdropMaterialRows& plan,
                                                          std::span<const model::BackdropMaterial> swaps) {
    std::vector<model::BackdropPiece> unmatched;
    for (std::size_t i = 0; i < swaps.size() && i < plan.record_of.size(); ++i) {
        const model::BackdropPiece& piece = swaps[i].piece;
        const u32 record = plan.record_of[i];
        u32 material_row = 0;
        std::memcpy(&material_row, plan.records[record].data() + 20, 4);
        bool matched = false;
        if (piece.mesh_row < decoded.meshes.size()) {
            const MeshListRow& m = decoded.meshes[piece.mesh_row];
            for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count && d < decoded.draws.size(); ++d) {
                if (decoded.draws[d].first_index != piece.first_index) continue;
                const std::size_t at = decoded.draws_offset + static_cast<std::size_t>(d) * kStrideDraw;
                if (at + kStrideDraw > header.size()) continue;
                if (matched) {
                    put_u32(header, at + kDrawIndexCount, 0);
                    continue;
                }
                put_u32(header, at + kDrawMaterial, material_row);
                put_u32(header, at + kDrawInstance, record);
                matched = true;
            }
        }
        if (!matched) unmatched.push_back(piece);
    }
    return unmatched;
}

}  // namespace echo::codecs
