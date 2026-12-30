#include "emit_detail.hpp"
#include "steps_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>

#include <echo/assembler/script_reach.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/texture_resource.hpp>

namespace echo::quest::emit {
namespace {

constexpr u32 kLarge = 2048;   // px; from here on a picture is 1 to 21 MB, worth a copy

struct Row {
    AssetKey        key;
    std::vector<u8> bytes;
};

void rename_ids(std::vector<u8>& bytes, const std::map<u64, u64>& names) {
    for (std::size_t at = 0; at + sizeof(u64) <= bytes.size();) {
        u64 id;
        std::memcpy(&id, bytes.data() + at, sizeof id);
        const auto to = names.find(id);
        if (to != names.end()) std::memcpy(bytes.data() + at, &to->second, sizeof id);
        at += to != names.end() ? sizeof id : 1;
    }
}

}  // namespace

std::unordered_map<u64, u64> rename_streamed_levels(std::vector<u8>& header) {
    std::unordered_map<u64, u64> original_of;
    std::map<u64, u64>           names;
    for (const u64 level : streamed_levels_of(header)) {
        const u64 own = static_cast<u64>(rad_hash("quest_copy_picture_level_" + std::to_string(level)));
        names.emplace(level, own);
        original_of.emplace(own, level);
    }
    if (!names.empty()) rename_ids(header, names);
    return original_of;
}

bool one_colour_picture(const std::vector<u8>& pc_header, const std::vector<u8>& pc_pixels) {
    codecs::TextureReader reader;
    std::string           error;
    if (!reader.decode(pc_header, pc_pixels, error)) return false;
    const codecs::TextureResource& t = reader.resource();
    if (t.images.empty() || std::max(t.images[0].width, t.images[0].height) > 64) return false;
    const auto&      top = t.images[0];
    std::vector<f32> rgba;
    if (!codecs::decode_bc(t.dxgi_format, std::span<const u8>(t.image_data(0), top.bytes), (top.width + 3) / 4 * 4, (top.height + 3) / 4 * 4, rgba).ok()) return false;
    for (std::size_t i = 4; i < rgba.size(); ++i)
        if (i % 4 != 3 && std::abs(rgba[i] - rgba[i % 4]) > .02f) return false;
    return !rgba.empty();
}

std::optional<std::array<f32, 3>> mean_colour(const std::vector<u8>& pc_header, const std::vector<u8>& pc_pixels) {
    codecs::TextureReader reader;
    std::string           error;
    if (!reader.decode(pc_header, pc_pixels, error)) return std::nullopt;
    const codecs::TextureResource& t = reader.resource();
    std::size_t smallest = t.images.size();   // a 4 px mip holds the mean already
    for (std::size_t i = 0; i < t.images.size(); ++i)
        if (std::min(t.images[i].width, t.images[i].height) >= 4 && (smallest == t.images.size() || t.images[i].width < t.images[smallest].width)) smallest = i;
    if (smallest == t.images.size()) return std::nullopt;
    const auto&      mip = t.images[smallest];
    std::vector<f32> rgba;
    if (!codecs::decode_bc(t.dxgi_format, std::span<const u8>(t.image_data(smallest), mip.bytes), (mip.width + 3) / 4 * 4, (mip.height + 3) / 4 * 4, rgba).ok() || rgba.empty()) return std::nullopt;
    const bool srgb = codecs::dxgi_format_is_srgb(t.dxgi_format);
    std::array<f32, 3> mean{};
    for (std::size_t i = 0; i < rgba.size(); ++i)
        if (i % 4 != 3) mean[i % 4] += srgb ? std::pow(std::max(rgba[i], 0.f), 2.2f) : rgba[i];
    for (f32& v : mean) v /= static_cast<f32>(rgba.size() / 4);
    return mean;
}

Result<PictureCopies> copy_large_pictures(std::vector<Unit>& units, std::span<const CarryItem> outside, const RowSource& pc, const RowSource& quest,
                                          const std::set<AssetKey>& parent_assets, const ShadersetsOf& shadersets_of, const std::unordered_set<u64>& elsewhere) {
    const u64 texture = win10_type("cgtextureresource"), texture_gpu = detail::family_type_hash("cgtextureresource", true);
    const u64 material = win10_type("CGMaterialResource"), model = win10_type("CGInstancedModelResource"), load_list = win10_type("carchiveresource");
    const u64 streaming = win10_type("CGTextureStreamingResource"), shaderset = win10_type("CGShaderSetResource");
    PictureCopies out;

    std::vector<u64> large;
    for (const CarryItem& item : outside) {
        if (item.key.first != texture || item.outcome != CarryOutcome::Reference || parent_assets.contains(item.key)) continue;
        const std::optional<u64> android = android_type(texture);
        if (!android || !pc.has(texture, item.key.second) || !pc.has(texture_gpu, item.key.second)) continue;
        const Result<std::vector<u8>> header = quest.read(*android, item.key.second);
        const std::optional<BudgetTexture> held = header.ok() ? budget_texture_from_header(header.value()) : std::nullopt;
        if (held && std::max(held->width, held->height) >= kLarge) large.push_back(item.key.second);
    }
    if (large.empty()) return out;

    // The Quest game's own rows the level loads, without pixels and vertices.
    std::vector<Row>      stock;
    std::vector<u64>      ids = large;
    const IdScan          large_ids(large);
    std::map<u64, std::set<u64>> large_of;   // by material: the large pictures it binds
    std::unordered_set<u64>      read;       // pictures a shader reads; any other keeps its Quest name and stays out of the level
    for (const CarryItem& item : outside) {
        const auto [type, name] = item.key;
        if (item.outcome != CarryOutcome::Reference || type == texture || type == load_list || is_sidecar_type(type)) continue;
        const std::optional<u64> android = android_type(type);
        if (!android) continue;
        Result<std::vector<u8>> bytes = quest.read(*android, name);
        if (!bytes.ok()) return out;   // what it names is unknown, so nothing may be taken away
        if (type == material) {
            large_ids.scan(bytes.value(), [&](u64 id) { large_of[name].insert(id); });
            if (const auto bound = large_of.find(name); bound != large_of.end()) {
                const std::unordered_set<u64> unread = pictures_not_read(bytes.value(), name, quest, shadersets_of);
                std::ranges::copy_if(bound->second, std::inserter(read, read.end()), [&](u64 picture) { return !unread.contains(picture); });
            }
        }
        stock.push_back({item.key, std::move(bytes.value())});
    }
    for (const auto& [name, pictures] : large_of) ids.push_back(name);

    // A material counts when only the map's own meshes name it. A stock model of the same name that nothing places any
    // more goes with it; one that is still placed is named by a table of the map.
    std::map<u64, std::vector<EmitRow*>> meshes;
    std::vector<EmitRow*>                own_materials;   // they bind the copies too
    std::set<u64>                        fixed;
    const IdScan                         scan(ids);
    for (Unit& u : units)
        for (EmitRow& r : u.rows) {
            // PC shaders stay behind, and the lists name every texture whether or not anything shows it.
            if (r.type == load_list || r.type == streaming || r.type == shaderset || is_sidecar_type(r.type)) continue;
            const bool shared = elsewhere.contains(r.name);
            if (r.type == material && !shared) {
                own_materials.push_back(&r);
                continue;
            }
            scan.scan(r.bytes, [&](u64 id) {
                if (r.type != model || shared || !large_of.contains(id)) fixed.insert(id);
                else if (meshes[id].empty() || meshes[id].back() != &r) meshes[id].push_back(&r);
            });
        }
    std::multimap<u64, u64> named_by;   // a picture or a material, and the names of the stock rows that hold it
    for (const Row& row : stock)
        scan.scan(row.bytes, [&](u64 id) { named_by.emplace(id, row.key.second); });
    const auto free = [&](u64 name) {
        const auto [first, last] = named_by.equal_range(name);
        return meshes.contains(name) && !fixed.contains(name) && !parent_assets.contains({material, name})
            && std::all_of(first, last, [&](const auto& by) { return by.second == name; });
    };
    std::set<u64> copied;
    for (const auto& [name, pictures] : large_of)
        if (free(name)) copied.insert(name);
    std::map<u64, u64> names;
    for (const u64 picture : large) {
        const auto [first, last] = named_by.equal_range(picture);
        if (read.contains(picture) && !fixed.contains(picture) && first != last && std::all_of(first, last, [&](const auto& by) { return copied.contains(by.second); }))
            names.emplace(picture, static_cast<u64>(rad_hash("quest_copy_picture_" + std::to_string(picture))));
    }
    std::erase_if(copied, [&](u64 name) { return std::ranges::none_of(large_of.at(name), [&](u64 picture) { return names.contains(picture); }); });

    std::vector<Unit> added;   // the rows found above stay where they are until the end
    for (const auto& [picture, copy] : names) {
        Unit unit{.family = Family::F7, .carried = true};
        for (const u64 type : {texture, texture_gpu}) {
            Result<std::vector<u8>> bytes = pc.read(type, picture);
            if (!bytes.ok()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
            unit.rows.push_back({type, copy, std::move(bytes.value())});
        }
        out.original_of.merge(rename_streamed_levels(unit.rows.front().bytes));
        unit.inputs.push_back({texture, copy});
        added.push_back(std::move(unit));
        out.converted.push_back({texture, copy});
        out.listed.push_back({texture, copy});
        out.replaced.insert({texture, picture});
        out.original_of.emplace(copy, picture);
    }
    std::map<u64, u64> material_names;
    for (const u64 name : copied) {
        std::string pictures = std::to_string(name);   // two levels of a map may copy different pictures of one material
        for (const u64 picture : large_of.at(name))
            if (names.contains(picture)) pictures += "_" + std::to_string(picture);
        const u64 copy = static_cast<u64>(rad_hash("quest_copy_material_" + pictures));
        material_names.emplace(name, copy);
        const auto row = std::ranges::find(stock, AssetKey{material, name}, &Row::key);
        std::vector<u8> bytes = row->bytes;
        rename_ids(bytes, names);
        Unit unit{.family = Family::F6, .cause = "STANDIN"};
        unit.quest_rows.push_back({android_type(material).value_or(0), copy, std::move(bytes)});
        added.push_back(std::move(unit));
        out.listed.push_back({material, copy});
        out.original_of.emplace(copy, name);
        for (const CarryItem& item : outside)
            if (item.key.second == name && (item.key.first == material || item.key.first == model || item.key.first == streaming
                                            || item.key.first == detail::family_type_hash("CGInstancedModelResource", true)))
                out.replaced.insert(item.key);
    }
    if (!names.empty())
        for (EmitRow* r : own_materials) rename_ids(r->bytes, names);
    std::set<EmitRow*> renamed;
    for (const u64 name : copied)
        for (EmitRow* mesh : meshes.at(name))
            if (renamed.insert(mesh).second) rename_ids(mesh->bytes, material_names);
    std::ranges::move(added, std::back_inserter(units));
    return out;
}

}  // namespace echo::quest::emit
