#include <echo/quest/draw_rows.hpp>

#include <algorithm>
#include <cstring>
#include <functional>
#include <iterator>
#include <unordered_set>

#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/quest/row_source.hpp>

#include "emit_detail.hpp"
#include "steps_common.hpp"

namespace echo::quest {

namespace {

using codecs::ShadersetRowKey;
using VertexElements = std::vector<codecs::MeshVertexElement>;

constexpr std::size_t kRowElement = 16, kRowMaterial = 20;   // in a model header's and a scene's row; the shader set is at +0

template <class T>
T read_at(std::span<const u8> bytes, std::size_t at) {
    T value{};
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}

void write_row(std::span<u8> row, const ShadersetRowKey& key) {
    std::memcpy(row.data(), &key.shaderset, sizeof key.shaderset);
    std::memcpy(row.data() + kRowElement, &key.element, sizeof key.element);
}

ShadersetRowKey run_row(const codecs::KeyValue64& run) { return {run.key, static_cast<u32>(run.value & 0xFFFFFFFFu)}; }

// Per row, the vertex elements of every mesh that draws with it.
template <class Mesh>
std::vector<std::vector<VertexElements>> elements_by_row(const Mesh& mesh, std::size_t rows) {
    std::vector<std::vector<VertexElements>> out(rows);
    for (const auto& m : mesh.meshes) {
        if (m.vertex_buffer >= mesh.vertex_buffers.size()) continue;
        for (u32 d = m.draw_first; d < m.draw_first + m.draw_count && d < mesh.draws.size(); ++d) {
            if (mesh.draws[d].shaderset_index >= rows) continue;
            VertexElements& elements = out[mesh.draws[d].shaderset_index].emplace_back();
            for (const auto& e : mesh.vertex_buffers[m.vertex_buffer].elements)
                elements.push_back({e.usage, e.offset, e.type, e.components, e.usage_index, e.bytes, e.stream, e.step});
        }
    }
    return out;
}

// A model header's own rows; empty for a header the game would refuse.
std::vector<DrawRow> model_rows(u64 model, std::span<const u8> header) {
    const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header);
    codecs::MeshResourceReader mesh;
    std::string error;
    if (!facts.ok() || !mesh.decode_header(header, error)) return {};
    const std::size_t rows = facts.value().shaderset_rows.size();
    std::vector<std::vector<VertexElements>> draws = elements_by_row(mesh.resource(), rows);
    std::vector<DrawRow> out;
    for (std::size_t i = 0; i < rows; ++i) {
        const auto& [shaderset, element] = facts.value().shaderset_rows[i];
        out.push_back({DrawSite::Model, model, static_cast<u32>(i), facts.value().materials[facts.value().shaderset_materials[i]], {shaderset, element}, std::move(draws[i])});
    }
    return out;
}

std::vector<DrawRow> scene_rows(DrawSite site, u64 name, const codecs::SceneResource& scene, const std::vector<u8>& list, const std::vector<u8>& list_gpu) {
    codecs::MeshListReader mesh;
    std::string error;
    const std::size_t rows = scene.table_2888.size();
    std::vector<std::vector<VertexElements>> draws(rows);
    if (mesh.decode(list, list_gpu, error)) draws = elements_by_row(mesh.resource(), rows);
    std::vector<DrawRow> out;
    for (std::size_t i = 0; i < rows; ++i) {
        const std::span<const u8> row(scene.table_2888[i]);
        const u32 material = read_at<u32>(row, kRowMaterial);
        if (material >= scene.symbols_2832.size()) continue;
        out.push_back({site, name, static_cast<u32>(i), scene.symbols_2832[material], {read_at<u64>(row, 0), read_at<u32>(row, kRowElement)}, std::move(draws[i])});
    }
    return out;
}

// The model's header rows as the table draws them: by its run rows, whatever the header names.
std::vector<DrawRow> static_rows(const codecs::StaticInstanceResource& table, const codecs::StaticInstanceAsset& asset, std::span<const u8> header) {
    if (u64{asset.first_shaderset} + asset.shaderset_row_count > table.shadersets.size()) return {};
    std::vector<DrawRow> rows = model_rows(asset.model, header);
    if (rows.size() > asset.shaderset_row_count) rows.resize(asset.shaderset_row_count);
    for (DrawRow& r : rows) {
        r.site = DrawSite::Level;
        r.row = run_row(table.shadersets[asset.first_shaderset + r.index]);
    }
    return rows;
}

struct Types {
    u64 tables = emit::win10_type("CGStaticInstanceResource"), model = emit::win10_type("CGInstancedModelResource");
    u64 scene = emit::win10_type("CGSceneResource"), shaderset = emit::win10_type("CGShaderSetResource");
    u64 list = emit::win10_type("CGMeshListResource"), list_gpu = detail::family_type_hash("CGMeshListResource", true);
};

}  // namespace

QuestDrawRows::QuestDrawRows(const RowSource& quest) {
    const Types t;
    const auto  android = [](u64 win10) { return emit::android_type(win10).value_or(0); };
    const auto  read = [&](u64 win10, u64 name) -> std::vector<u8> {
        if (!quest.has(android(win10), name)) return {};
        Result<std::vector<u8>> bytes = quest.read(android(win10), name);
        return bytes.ok() ? std::move(bytes.value()) : std::vector<u8>{};
    };
    const u64  shaderset = android(t.shaderset);
    const auto add = [&](std::vector<DrawRow> rows) {
        for (DrawRow& r : rows) {
            if (!quest.has(shaderset, r.row.shaderset)) continue;   // a static model's own header names a placeholder no game ships
            sites_.try_emplace(r.row.shaderset, r.site);
            for (const VertexElements& elements : r.draws) {
                const auto [least, fresh] = elements_.try_emplace({r.row.shaderset, r.row.element}, elements);
                if (!fresh && elements.size() < least->second.size()) least->second = elements;
            }
            by_material_[r.material].push_back(std::move(r));
        }
    };
    std::unordered_map<u64, std::vector<u8>> headers;
    for (const u64 name : quest.names_of(android(t.model))) add(model_rows(name, headers[name] = read(t.model, name)));
    for (const u64 name : quest.names_of(android(t.tables))) {
        const Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(read(t.tables, name));
        if (!table.ok()) continue;
        for (const codecs::StaticInstanceAsset& asset : table.value().assets)
            if (const auto header = headers.find(asset.model); header != headers.end()) add(static_rows(table.value(), asset, header->second));
    }
    for (const u64 name : quest.names_of(android(t.scene))) {
        const Result<codecs::SceneResource> scene = codecs::decode_scene_resource(read(t.scene, name));
        const DrawSite site = quest.has(android(t.tables), name) ? DrawSite::Level : DrawSite::Scene;
        if (scene.ok()) add(scene_rows(site, name, scene.value(), read(t.list, name), read(t.list_gpu, name)));
    }
}

const std::vector<DrawRow>* QuestDrawRows::of(u64 material) const noexcept {
    const auto at = by_material_.find(material);
    return at == by_material_.end() ? nullptr : &at->second;
}

MaterialDraws QuestDrawRows::draws() const {
    MaterialDraws out;
    for (const auto& [material, rows] : by_material_)
        for (const DrawRow& r : rows)
            for (const VertexElements& elements : r.draws) out[material].push_back({r.owner, r.index, elements, r.row});
    return out;
}

std::optional<DrawSite> QuestDrawRows::site_of(u64 shaderset) const noexcept {
    const auto at = sites_.find(shaderset);
    return at == sites_.end() ? std::nullopt : std::optional(at->second);
}

std::span<const codecs::MeshVertexElement> QuestDrawRows::elements_of(const ShadersetRowKey& row) const noexcept {
    const auto at = elements_.find({row.shaderset, row.element});
    return at == elements_.end() ? std::span<const codecs::MeshVertexElement>{} : std::span<const codecs::MeshVertexElement>(at->second);
}

std::unordered_map<u64, DrawSite> pc_shader_sites(const RowSource& pc, const MaterialDraws& stock) {
    const Types t;
    std::unordered_map<u64, DrawSite> out;
    for (const auto& [material, draws] : stock)
        for (const codecs::DrawVertexLayout& d : draws)
            out.try_emplace(d.row.shaderset, pc.has(t.scene, d.model) && !pc.has(t.tables, d.model) ? DrawSite::Scene : DrawSite::Level);
    return out;
}

MaterialDraws family_draws(const RowSource& pc, const MaterialDraws& stock, const std::unordered_map<u64, DrawSite>& pc_sites, std::span<const std::string> levels) {
    const Types t;
    const auto  read = [&](u64 type, u64 name) {
        Result<std::vector<u8>> bytes = pc.has(type, name) ? pc.read(type, name) : Result<std::vector<u8>>(std::vector<u8>{});
        return bytes.ok() ? std::move(bytes.value()) : std::vector<u8>{};
    };
    std::unordered_set<u64> of_levels;
    for (const std::string& level : levels) {
        const u64 name = static_cast<u64>(rad_hash(level));
        if (const Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(read(t.tables, name)); table.ok())
            for (const codecs::KeyValue64& run : table.value().shadersets) of_levels.insert(run.key);
        if (const Result<codecs::SceneResource> scene = codecs::decode_scene_resource(read(t.scene, name)); scene.ok())
            for (const DrawRow& r : scene_rows(DrawSite::Level, name, scene.value(), {}, {})) of_levels.insert(r.row.shaderset);
    }
    MaterialDraws out;
    for (const auto& [material, draws] : stock) {
        const auto drawn_here = [&](const codecs::DrawVertexLayout& d) { return of_levels.contains(d.row.shaderset); };
        const bool ours = std::ranges::any_of(draws, drawn_here);
        const auto counts = [&](const codecs::DrawVertexLayout& d) {
            const auto site = pc_sites.find(d.row.shaderset);
            return !ours || drawn_here(d) || (site != pc_sites.end() && site->second != DrawSite::Level);
        };
        std::ranges::copy_if(draws, std::back_inserter(out[material]), counts);
    }
    return out;
}

namespace emit {

Status visit_draw_rows(std::vector<Unit>& units, const RowSource* pc_stock, const RowSwitch& visit) {
    const Types t;
    std::unordered_map<AssetKey, const EmitRow*, AssetKeyHash> own;
    for (const Unit& u : units)
        for (const EmitRow& r : u.rows)
            if (r.type == t.tables || r.type == t.model || r.type == t.list || r.type == t.list_gpu || r.type == t.shaderset)
                own.emplace(AssetKey{r.type, r.name}, &r);
    const auto has = [&](u64 type, u64 name) { return own.contains({type, name}) || (pc_stock != nullptr && pc_stock->has(type, name)); };
    const auto read = [&](u64 type, u64 name) -> std::vector<u8> {
        if (const auto at = own.find({type, name}); at != own.end()) return at->second->bytes;
        if (!has(type, name)) return {};
        Result<std::vector<u8>> bytes = pc_stock->read(type, name);
        return bytes.ok() ? std::move(bytes.value()) : std::vector<u8>{};
    };
    // The placeholder a static model's own header names stays: the level's table names its shader.
    const auto to = [&](const DrawRow& r) { return has(t.shaderset, r.row.shaderset) ? visit(r) : std::nullopt; };

    for (Unit& u : units) {
        if (u.native || u.reference) continue;
        for (EmitRow& row : u.rows) {
            Result<std::vector<u8>> bytes = std::vector<u8>{};
            bool edited = false;
            if (row.type == t.tables) {
                Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(row.bytes);
                if (!table.ok())
                    return detail::blocking("QUEST.EMIT.REPORT.DEFECT", "a static-instance table does not decode, so its materials cannot switch to Quest rows",
                                            detail::IdSubject{row.name, IdKind::Asset});
                for (const codecs::StaticInstanceAsset& asset : table.value().assets)
                    for (const DrawRow& r : static_rows(table.value(), asset, read(t.model, asset.model)))
                        if (const std::optional<DrawSwitch> next = to(r)) {
                            codecs::KeyValue64& run = table.value().shadersets[asset.first_shaderset + r.index];
                            run = {next->row.shaderset, (run.value & ~u64{0xFFFFFFFFu}) | next->row.element};
                            edited = true;
                        }
                if (edited) bytes = codecs::encode_static_instance_resource(table.value());
            } else if (row.type == t.model) {
                const Result<std::vector<codecs::MeshTablePlacement>> tables = codecs::mesh_table_placements(row.bytes);
                if (!tables.ok()) continue;
                const auto shadersets = std::ranges::find(tables.value(), "meshshadersets", &codecs::MeshTablePlacement::name);
                if (shadersets == tables.value().end()) continue;
                for (const DrawRow& r : model_rows(row.name, row.bytes))
                    if (const std::optional<DrawSwitch> next = to(r))
                        write_row(std::span(row.bytes).subspan(shadersets->payload_offset + r.index * shadersets->stride, shadersets->stride), next->row);
            } else if (row.type == t.scene) {
                Result<codecs::SceneResource> scene = codecs::decode_scene_resource(row.bytes);
                if (!scene.ok())
                    return detail::blocking("QUEST.EMIT.REPORT.DEFECT", "a scene does not decode, so its materials cannot switch to Quest rows",
                                            detail::IdSubject{row.name, IdKind::Asset});
                const DrawSite site = has(t.tables, row.name) ? DrawSite::Level : DrawSite::Scene;
                for (const DrawRow& r : scene_rows(site, row.name, scene.value(), read(t.list, row.name), read(t.list_gpu, row.name)))
                    if (const std::optional<DrawSwitch> next = to(r)) {
                        const std::span<u8> drawn(scene.value().table_2888[r.index]);
                        write_row(drawn, next->row);
                        if (next->scene_material != 0) scene.value().symbols_2832[read_at<u32>(drawn, kRowMaterial)] = next->scene_material;
                        edited = true;
                    }
                if (edited) bytes = codecs::encode_scene_resource(scene.value());
            }
            if (!edited) continue;
            if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
            row.bytes = std::move(bytes.value());
        }
    }
    return Status{};
}

Status switch_model_materials(std::vector<Unit>& units, const std::map<std::pair<u64, u64>, u64>& to) {
    const u64 model = win10_type("CGInstancedModelResource");
    for (Unit& u : units)
        for (EmitRow& row : u.rows) {
            const auto first = to.lower_bound({row.name, 0});
            if (row.type != model || first == to.end() || first->first.first != row.name) continue;
            const Result<std::vector<codecs::MeshTablePlacement>> tables = codecs::mesh_table_placements(row.bytes);
            if (!tables.ok()) return Status(std::vector<Diagnostic>(tables.diagnostics().begin(), tables.diagnostics().end()));
            const auto names = std::ranges::find(tables.value(), "materialnames", &codecs::MeshTablePlacement::name);
            for (std::size_t i = 0; names != tables.value().end() && i < names->count; ++i) {
                const std::span<u8> at = std::span(row.bytes).subspan(names->payload_offset + i * names->stride, sizeof(u64));
                const auto          copy = to.find({row.name, read_at<u64>(at, 0)});
                if (copy != to.end()) std::memcpy(at.data(), &copy->second, sizeof(u64));
            }
        }
    return Status{};
}

}  // namespace emit

}  // namespace echo::quest
