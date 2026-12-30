#include "emit_detail.hpp"

#include <algorithm>
#include <cstring>

#include <echo/assembler/script_reach.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/codecs/texture_streaming.hpp>
#include <echo/quest/quest_shaderset.hpp>

namespace echo::quest::emit {
namespace {

constexpr std::size_t kArraySizeAt = 208;   // codecs::TextureResource::array_size

struct Types {
    u64 texture = win10_type("cgtextureresource");
    u64 material = win10_type("CGMaterialResource");
    u64 shaderset = win10_type("CGShaderSetResource");
    u64 lightmap = win10_type("CGLightMapResource");
    u64 streaming = win10_type("CGTextureStreamingResource");
    u64 load_list = win10_type("carchiveresource");
    u64 script_module = win10_type("StreamingScript");
    u64 script = win10_type("CScriptResource");
    // A load list and a streaming list name every texture of a level, whether or not anything shows it.
    bool is_list(u64 type) const { return type == streaming || type == load_list; }
};

// The input names the Quest build of a shaderset reads; nothing when it cannot be read.
class QuestShaderInputs {
public:
    QuestShaderInputs(const RowSource& quest, u64 win10_shaderset)
        : quest_(quest), type_(android_type(win10_shaderset).value_or(0)) {}

    const std::unordered_set<u64>* of(u64 shaderset) {
        const auto [at, fresh] = sets_.try_emplace(shaderset);
        if (fresh) at->second = read(shaderset);
        return at->second ? &*at->second : nullptr;
    }

private:
    std::optional<std::unordered_set<u64>> read(u64 shaderset) const {
        if (!quest_.has(type_, shaderset)) return std::nullopt;
        const Result<std::vector<u8>> body = quest_.read(type_, shaderset);
        if (!body.ok()) return std::nullopt;
        const auto elements = decode_shaderset_inputs(body.value());
        if (!elements.ok()) return std::nullopt;
        std::unordered_set<u64> names;
        for (const std::vector<ShaderInput>& inputs : elements.value())
            for (const ShaderInput& i : inputs) names.insert(i.inputname);
        return names;
    }

public:
    // Does a shader the level draws the material with read this input? Yes when its shaders are unknown.
    bool read(const ShadersetsOf& shadersets_of, u64 material, u64 input) {
        const auto sets = shadersets_of.find(material);
        if (sets == shadersets_of.end() || sets->second.empty()) return true;
        return std::ranges::any_of(sets->second, [&](u64 set) {
            const std::unordered_set<u64>* inputs = of(set);
            return inputs == nullptr || inputs->contains(input);
        });
    }

private:
    const RowSource& quest_;
    u64              type_;
    std::unordered_map<u64, std::optional<std::unordered_set<u64>>> sets_;
};

template <typename Visit>
bool for_each_binding(const std::vector<u8>& material, Visit&& visit) {
    codecs::MaterialReader reader;
    std::string            error;
    if (!reader.decode(material, error)) return false;
    const codecs::MaterialResource& m = reader.resource();
    const bool opaque = !codecs::material_type_is_transparent(m.material_type);
    for (const auto& [input, texture] : m.texture_bindings) visit(input, texture, opaque);
    for (const codecs::MaterialShaderInput& i : m.shader_inputs) visit(i.inputname, i.textureassetid, opaque);
    return true;
}

}  // namespace

std::unordered_set<u64> pictures_not_read(const std::vector<u8>& material, u64 name, const RowSource& quest, const ShadersetsOf& shadersets_of) {
    QuestShaderInputs       inputs(quest, win10_type("CGShaderSetResource"));
    std::unordered_set<u64> bound, read;
    for_each_binding(material, [&](u64 input, u64 texture, bool) {
        bound.insert(texture);
        if (inputs.read(shadersets_of, name, input)) read.insert(texture);
    });
    std::erase_if(bound, [&](u64 texture) { return read.contains(texture); });
    return bound;
}

std::vector<u64> streamed_levels_of(std::span<const u8> pc_header) {
    std::vector<u64> out;
    if (pc_header.size() < codecs::TextureResource::kPayloadStart) return out;
    for (u32 slot = 0; slot < codecs::TextureResource::kMaxMips; ++slot) {
        std::int64_t id = -1;
        std::memcpy(&id, pc_header.data() + 8 * slot, 8);
        if (id != -1) out.push_back(static_cast<u64>(id));
    }
    return out;
}

TextureUses read_texture_uses(const TextureUseInput& in) {
    const Types             t;
    TextureUses             out;
    std::vector<u64>        textures, materials;   // the ones this export writes that the Quest stock does not hold
    const auto on_quest = [&](u64 type, u64 name) {
        const std::optional<u64> android = android_type(type);
        return android && in.quest.has(*android, name);
    };
    std::unordered_map<u64, u32> slices;
    for (const Unit& u : in.units)
        for (const EmitRow& r : u.rows) {
            if (r.type == t.material && !on_quest(r.type, r.name)) materials.push_back(r.name);
            if (r.type != t.texture || u.native) continue;
            textures.push_back(r.name);
            if (on_quest(r.type, r.name)) out.used.emplace(r.name, TextureUse::Elsewhere);   // a stock Quest row may show it too
            if (r.bytes.size() >= kArraySizeAt + 4) std::memcpy(&slices[r.name], r.bytes.data() + kArraySizeAt, 4);
        }

    const auto use = [&](u64 texture, TextureUse how) {
        const auto [at, fresh] = out.used.emplace(texture, how);
        if (!fresh) at->second = std::max(at->second, how);
    };
    std::vector<u64> named = textures, stock;   // `stock`: Quest's own textures in the level's load list
    for (const CarryItem& item : in.outside)
        if (item.key.first == t.texture && item.outcome == CarryOutcome::Reference) stock.push_back(item.key.second);
    named.insert(named.end(), stock.begin(), stock.end());
    const IdScan texture_ids(named), material_ids(materials);
    std::unordered_set<u64> undrawn = in.undrawn;
    if (!stock.empty() || !undrawn.empty()) {   // the Quest game's own files the level loads show what they name
        const std::vector<u64> listed(undrawn.begin(), undrawn.end());
        const IdScan           undrawn_ids(listed);
        for (const CarryItem& item : in.outside) {
            const auto [type, name] = item.key;
            if (item.outcome != CarryOutcome::Reference || type == t.material || type == t.texture || t.is_list(type) || is_sidecar_type(type)) continue;
            for (const u64 row_type : {type, type == t.script ? t.script_module : u64{0}}) {
                const u64 android = android_type(row_type).value_or(0);
                if (android == 0 || !in.quest.has(android, name)) continue;
                const Result<std::vector<u8>> bytes = in.quest.read(android, name);
                if (!bytes.ok()) continue;
                texture_ids.scan(bytes.value(), [&](u64 id) { out.used.emplace(id, TextureUse::Elsewhere); });
                undrawn_ids.scan(bytes.value(), [&](u64 id) { undrawn.erase(id); });
            }
        }
    }
    std::unordered_set<u64> drawn_materials;
    for (const Unit& u : in.units)
        for (const EmitRow& r : u.rows) {
            if (r.type == t.streaming) {
                const Result<codecs::TextureStreamingResource> list = codecs::decode_texture_streaming(r.bytes);
                if (!list.ok()) continue;
                for (const codecs::TextureStreamingScale& s : list.value().scales) {
                    if (s.texture >= list.value().textures.size() || !(s.scale > 0.f)) continue;
                    const auto [at, fresh] = out.smallest_scale.emplace(list.value().textures[s.texture], s.scale);
                    if (!fresh) at->second = std::min(at->second, s.scale);
                }
                continue;
            }
            if (r.type == t.lightmap) {
                const Result<codecs::LightMapResource> table = codecs::read_light_map_resource(r.bytes);
                if (!table.has_value()) {
                    texture_ids.scan(r.bytes, [&](u64 id) { use(id, TextureUse::Elsewhere); });
                    continue;
                }
                for (const auto& page : table.value().pages) {
                    use(page[0], TextureUse::Elsewhere);
                    const auto light = slices.find(page[0]), occlusion = slices.find(page[1]);
                    if (light != slices.end() && occlusion != slices.end()) out.lightmap_sets[page[0]] = occlusion->second;
                }
                continue;
            }
            if (r.type == t.material || u.family == Family::F7 || r.type == t.shaderset || is_sidecar_type(r.type) || t.is_list(r.type)) continue;
            material_ids.scan(r.bytes, [&](u64 id) {
                if (u.family != Family::F5 || !undrawn.contains(id)) drawn_materials.insert(id);
            });
            // A model names materials, never textures; scanning its bytes would only find chance matches.
            if (u.family != Family::F5) texture_ids.scan(r.bytes, [&](u64 id) { use(id, TextureUse::Elsewhere); });
        }

    const auto use_as = [&](u64 input, u64 texture, bool opaque) {
        const codecs::InputRole role = codecs::shader_input_role(input);
        const bool plain = role == codecs::InputRole::Albedo || role == codecs::InputRole::Normal || role == codecs::InputRole::Surface;
        use(texture, opaque && plain ? TextureUse::Surface : TextureUse::Material);
    };
    QuestShaderInputs       shader_inputs(in.quest, t.shaderset);
    std::unordered_set<u64> named_on_pc;   // textures whose reason to be in the level is known: some material binds them
    const auto read_on_quest = [&](u64 material, u64 input) { return shader_inputs.read(in.shadersets_of, material, input); };
    for (const Unit& u : in.units)
        for (const EmitRow& r : u.rows) {
            if (r.type != t.material) continue;
            const bool drawn = drawn_materials.contains(r.name) || on_quest(r.type, r.name);
            const bool decoded = for_each_binding(r.bytes, [&](u64 input, u64 texture, bool opaque) {
                named_on_pc.insert(texture);
                if (!drawn || !read_on_quest(r.name, input)) return;
                use_as(input, texture, opaque);
                if (on_quest(t.texture, texture)) out.stock.insert(texture);
            });
            if (!decoded) texture_ids.scan(r.bytes, [&](u64 id) { use(id, TextureUse::Elsewhere); });
            if (!in.pc.has(r.type, r.name)) continue;
            if (const Result<std::vector<u8>> pc = in.pc.read(r.type, r.name); pc.ok())   // a stand-in drops the pictures it cannot show
                for_each_binding(pc.value(), [&](u64, u64 texture, bool) { named_on_pc.insert(texture); });
        }

    const std::unordered_set<u64> written(textures.begin(), textures.end());
    for (const Unit& u : in.units)
        for (const EmitRow& r : u.quest_rows)   // a copy of a Quest material (picture_copies.cpp)
            if (r.type == android_type(t.material) && !u.native)
                for_each_binding(r.bytes, [&](u64 input, u64 texture, bool opaque) {
                    named_on_pc.insert(texture);
                    if (!read_on_quest(r.name, input)) return;
                    if (written.contains(texture)) use_as(input, texture, opaque);
                    else if (on_quest(t.texture, texture)) out.stock.insert(texture);
                });

    // A texture goes only when what named it on PC is known and is not on Quest. A stock row the headset has already
    // never needs a texture the headset lacks, so those rows explain a texture here and never keep it.
    std::unordered_set<u64> unexplained;
    for (const u64 name : textures)
        if (!out.used.contains(name)) (named_on_pc.contains(name) ? out.unused : unexplained).insert(name);
    const std::vector<u64> open(unexplained.begin(), unexplained.end());
    const IdScan           open_ids(open);
    const auto explain = [&](std::span<const u8> bytes) {
        open_ids.scan(bytes, [&](u64 id) {
            if (unexplained.erase(id)) out.unused.insert(id);
        });
    };
    for (const Unit& u : in.units)
        for (const EmitRow& r : u.rows)
            if (r.type == t.lightmap || r.type == t.shaderset) explain(r.bytes);   // a PC shader's own textures are the Quest material's by now
    // A map with new lighting still lists the baked light of the level it was copied from.
    for (const std::string& level : in.stock_levels)
        if (const u64 name = static_cast<u64>(rad_hash(level)); in.pc.has(t.lightmap, name))
            if (const Result<std::vector<u8>> bytes = in.pc.read(t.lightmap, name); bytes.ok()) explain(bytes.value());
    for (const CarryItem& item : in.outside) {
        const auto [type, name] = item.key;
        if (type == t.material && item.outcome == CarryOutcome::Reference) {
            if (Result<std::vector<u8>> bytes = in.quest.read(android_type(type).value_or(0), name); bytes.ok())
                for_each_binding(bytes.value(), [&](u64 input, u64 texture, bool) {
                    named_on_pc.insert(texture);
                    if (texture != 0 && texture != ~0ull && !undrawn.contains(name) && read_on_quest(name, input) && on_quest(t.texture, texture)) out.stock.insert(texture);
                });
        }
        if (unexplained.empty() || type == t.texture || t.is_list(type) || is_sidecar_type(type)) continue;
        for (const u64 row_type : {type, type == t.script ? t.script_module : u64{0}}) {
            if (row_type == 0 || !in.pc.has(row_type, name)) continue;
            Result<std::vector<u8>> bytes = in.pc.read(row_type, name);
            if (bytes.ok()) explain(bytes.value());
        }
    }
    for (const u64 name : unexplained) out.used.emplace(name, TextureUse::Elsewhere);
    for (const u64 name : stock)
        if (named_on_pc.contains(name) && !out.used.contains(name) && !out.stock.contains(name)) out.unread_stock.insert(name);
    return out;
}

}  // namespace echo::quest::emit
