#pragma once
// Box cuts on one mesh row of a stock model (BOXCUT). A vertex the cut makes is a blend of a source triangle's
// corners: its record starts as the heaviest corner's and every element is blended in its own format (normals and
// tangents renormalised). A cap vertex sits on the box face and takes that face's normal, signed as the row's own
// normals sit against its winding. Each draw keeps one contiguous vertex span, as stock rows have.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

struct CutRow {
    MeshVertexBuffer          vertex_buffer;   // stream offsets into `vertices`
    std::vector<std::uint8_t> vertices;
    std::uint32_t             index_stride{};
    std::vector<std::uint8_t> indices;
    std::vector<MeshDraw>     draws;           // the row's draws, row-relative
    std::vector<std::uint8_t> draw_alive;      // parallel to draws; a draw the cut empties is cleared
    std::vector<VertexSource> sources;         // per vertex; a made vertex names its heaviest corner's source
};

struct RowCutStats {
    std::uint32_t replaced{}, pieces{}, caps{}, open_chains{};
};

// Applies `cuts` in order. False, with `error` set, when the row cannot be cut (no float3 position, or too many
// vertices for 16-bit indices); the row is then unchanged.
bool cut_mesh_row(CutRow& row, std::span<const model::ModelCut> cuts, RowCutStats& stats, std::string& error);

// The same cut on an imported mesh: every attribute the body carries is blended (tangent .w stays +1), each submesh
// keeps its triangles and gains the pieces and caps made from them, and a submesh the cut empties is dropped. The
// body comes back unchanged when the box misses it (stats.replaced stays 0).
Result<model::MeshBody> cut_mesh_body(const model::MeshBody& body, const model::ModelCut& cut, RowCutStats& stats);

}  // namespace echo::codecs
