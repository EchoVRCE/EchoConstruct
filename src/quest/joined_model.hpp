#pragma once
// Draws of several models written as one model: the geometry half of the static merge (static_merge.cpp).
#include <array>
#include <span>
#include <vector>

#include <echo/codecs/mesh_encoder.hpp>
#include <echo_contracts.hpp>

namespace echo::quest {

// p' = linear * p + offset, in doubles so a chain of placements stays well inside a millimetre.
struct Affine {
    std::array<double, 9> linear{1, 0, 0, 0, 1, 0, 0, 0, 1};   // rows
    std::array<double, 3> offset{};

    std::array<double, 3> point(const std::array<double, 3>& p) const;
    double                determinant() const;
};
Affine affine_of(const Quat& rotation, const Vec3& position, const Vec3& scale);
Affine operator*(const Affine& outer, const Affine& inner);
Affine inverse(const Affine&);

struct SourceModel {
    codecs::MeshImage                       image;
    std::vector<codecs::MeshTablePlacement> tables;
    std::vector<u8>                         header;

    std::span<const u8> table_row(std::size_t slot, std::size_t row) const;
    std::span<const u8> shaderset_row(u32 row) const;
    std::size_t         shaderset_count() const;
};
// Refuses a model the join cannot carry whole: a dynamic one, or one with morphs or other tables it would drop.
Result<SourceModel> read_source_model(std::vector<u8> header, std::span<const u8> gpu);

// Everything two draws must share to become one: material, vertex format and the engine words the
// codec carries without a name. The level replaces the rest of a shader row at load. Empty when the draw's vertices are in a layout the join cannot transform.
std::vector<u8> draw_state(const SourceModel&, u32 mesh_row, u32 draw);

// What one draw puts into a joined mesh.
struct DrawMesh {
    std::vector<u32>                  vertices;   // each a vertex of the draw, counted from its first; one may come twice
    std::vector<u32>                  corners;    // three per triangle, into `vertices`
    std::vector<std::array<float, 3>> normals;    // per vertex, in the model's space: zero keeps its own. Empty: all do
};
// The vertices the draw's triangles use, ascending. An import's draws all state the whole model's vertices. Only for a
// draw that has a draw_state; empty when an index lies outside its vertices.
DrawMesh used_mesh(const SourceModel&, u32 mesh_row, u32 draw);

struct JoinedPiece {
    const SourceModel* model{};
    u32                mesh_row{}, draw{};
    const DrawMesh*    mesh{};
    const Affine*      to_model{};   // null: already in the joined model's space, copied bit for bit
};
// Each entry of `rows` is one mesh row holding one draw; its pieces share their draw_state.
struct JoinedModel {
    codecs::MeshBlobPair             blobs;
    std::vector<std::pair<u32, u32>> shaderset_source;   // per shader row: a joined row, and the row in the model of its first piece
};
Result<JoinedModel> join_model(std::span<const std::vector<JoinedPiece>> rows);

// Such a draw is only ever a piece on its own: it can't share a mesh row with another.
bool has_extra_shaders(const codecs::MeshDraw&);

}  // namespace echo::quest
