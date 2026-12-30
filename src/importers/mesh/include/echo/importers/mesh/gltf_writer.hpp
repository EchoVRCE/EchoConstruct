#pragma once
// Binary glTF 2.0 (.glb) out: the editor's Export mesh, which the interchange importer reads back.
// Positions are glTF's own space (Y-up metres, right-handed), the same as the editor's, so nothing is
// converted; UVs are written as stored, as the importer reads them.
#include <echo/foundation/primitives.hpp>

#include <iosfwd>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace echo::importers::mesh {

// One image, embedded in the binary chunk as PNG.
struct GltfImage {
    std::string     name;
    std::vector<u8> png;
};

// A text value with ids in it: `lead`, then each id as 16 lowercase hex digits joined by ':', then `tail`. The ids
// stay numbers until the GLB is streamed. A plain string is all lead.
struct GltfKeyText {
    std::string      lead;
    std::vector<u64> ids;
    std::string      tail;

    GltfKeyText() = default;
    GltfKeyText(std::string text) : lead(std::move(text)) {}   // NOLINT(google-explicit-constructor): a plain value
    GltfKeyText(std::string lead_text, std::vector<u64> id_list, std::string tail_text = {})
        : lead(std::move(lead_text)), ids(std::move(id_list)), tail(std::move(tail_text)) {}
};

struct GltfMaterial {
    std::string name;
    std::optional<u32> base_colour;   // index into GltfScene::images
    std::optional<u32> normal;
    // Every map the material samples, by shader input name, written to the material's extras as
    // "emk2_textures": {input: texture index}.
    std::vector<std::pair<std::string, u32>> textures;
    // The game material a mesh export's slot stands for: the name is written "emk2:<16 hex>:<name>", the token
    // importers::exported_game_material reads back. Unset: the name as it is.
    std::optional<u64> game_material;
};

struct GltfPart {
    u32 first_index{};
    u32 index_count{};
    u32 material{};   // index into GltfScene::materials
};

struct GltfMesh {
    std::string       name;
    std::vector<Vec3> positions;
    std::vector<Vec3> normals;    // empty, or one per position
    std::vector<Vec4> tangents;   // empty, or one per position
    std::vector<Vec2> uv0;        // empty, or one per position
    std::vector<Vec2> uv1;        // empty, or one per position: the lightmap UV
    std::vector<u32>  indices;    // triangle list
    std::vector<GltfPart> parts;
    std::optional<Trs> transform;   // the node's; none leaves it at the origin
    std::vector<std::pair<std::string, GltfKeyText>> extras;   // written to the node's extras as strings
};

struct GltfScene {
    std::vector<GltfMesh>     meshes;
    std::vector<GltfMaterial> materials;
    std::vector<GltfImage>    images;
};

// Writes the .glb to `out`, which is a file: ids are spelled only there. Refuses GLTF.WRITE.* when a mesh is
// inconsistent (attribute counts, an index past its vertices, a part outside its indices or naming no material, an
// image index past the images), writing nothing.
Status write_glb(std::ostream& out, const GltfScene&);
// The same bytes in memory, for a scene with no ids in its text (GLTF.WRITE.IDS otherwise: stream it to its file).
Result<std::vector<u8>> write_glb(const GltfScene&);

}  // namespace echo::importers::mesh
