#pragma once
// The rows a level draws with. A row names the shader set, the element and the material of some draws, in three places:
// a static-instance table, a model's own header and a scene. The game builds a shader set for one of them: no stock
// level, PC or Quest, names a set of one place in another.

#include <echo_contracts.hpp>

#include <map>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include <echo/codecs/material_convert.hpp>
#include <echo/codecs/mesh_resource.hpp>

namespace echo::quest {

class RowSource;

enum class DrawSite : u8 { Level, Model, Scene };   // Level: a static-instance table, or the scene of a level that has one

struct DrawRow {
    DrawSite                site{};
    u64                     owner{};      // the model, or the scene
    u32                     index{};      // among the owner's rows
    u64                     material{};
    codecs::ShadersetRowKey row;          // what it draws with
    std::vector<std::vector<codecs::MeshVertexElement>> draws;   // the vertex elements of each mesh drawing with it
};

using MaterialDraws = std::map<u64, std::vector<codecs::DrawVertexLayout>>;   // by material

// Every row of the stock Quest levels that names a shader set the Quest data holds.
class QuestDrawRows {
public:
    explicit QuestDrawRows(const RowSource& quest);

    const std::vector<DrawRow>* of(u64 material) const noexcept;
    MaterialDraws               draws() const;
    std::optional<DrawSite>     site_of(u64 shaderset) const noexcept;
    // What a mesh must hold for the row, from the plainest mesh Quest draws with it; empty when none is seen.
    std::span<const codecs::MeshVertexElement> elements_of(const codecs::ShadersetRowKey&) const noexcept;

private:
    std::unordered_map<u64, std::vector<DrawRow>>                          by_material_;
    std::unordered_map<u64, DrawSite>                                      sites_;
    std::map<std::pair<u64, u32>, std::vector<codecs::MeshVertexElement>> elements_;
};

// The place each PC stock shader set is built for, from every PC stock draw; a set only model headers name is absent.
std::unordered_map<u64, DrawSite> pc_shader_sites(const RowSource& pc, const MaterialDraws& stock);

// The stock draws that decide a material of a map made of these stock levels: another map lights its walls another way, so
// its level draws don't count. A material none of `levels` draws keeps every draw.
MaterialDraws family_draws(const RowSource& pc, const MaterialDraws& stock, const std::unordered_map<u64, DrawSite>& pc_sites, std::span<const std::string> levels);

}  // namespace echo::quest
