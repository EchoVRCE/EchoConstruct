#pragma once

// The decoded source, before anything is written into the Document. Keeping the two apart is what
// lets the replay be granular: `interchange.cpp` re-authors every field through the editing facade
// rather than installing an object, exactly as the stock importer does.
//
// This is SOURCE space and SOURCE units. Nothing here has been through the basis conversion; that
// happens once, at the boundary, in interchange.cpp.

#include <array>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::importers::mesh {

struct SourcePrimitive {
    std::vector<Vec3> positions;
    std::vector<Vec3> normals;
    std::vector<Vec4> tangents;
    std::vector<Vec2> uv0;
    std::vector<Vec2> uv1;
    std::vector<u32>  colors_rgba8;
    std::vector<u32>  indices;
    int               material{-1};
    std::vector<std::array<u32, 4>> joints;    // read only from a file with skins
    std::vector<Vec4>               weights;
};

struct SourceMesh {
    std::string                  name;
    std::vector<SourcePrimitive> primitives;
};

// ★★ THE ROLE COMES FROM THE INPUT NAME, NEVER FROM THE ENCODING. `input_name` is the name of the
//    material INPUT the image is wired into -- "basecolor", "normal", "occlusion" -- taken from the
//    glTF material's own member name (`baseColorTexture`, `normalTexture`). A texture's sRGB-ness
//    tells you how its bytes are ENCODED and says nothing about what it IS: the fixture in
//    tests/blender ships an sRGB base colour AND a linear normal map, and the base colour is the
//    SECOND image in the file, so any rule keyed on order or on colour space gets it backwards.
struct SourceTextureBinding {
    std::string input_name;
    int         image{-1};
};

// glTF alphaMode. Blender's Principled alpha reaches a .blend import this way (its glTF exporter writes it).
enum class AlphaMode : u8 { Opaque, Mask, Blend };

struct SourceMaterial {
    std::string                              name;
    bool                                     double_sided{false};
    AlphaMode                                alpha_mode{AlphaMode::Opaque};
    f32                                      alpha_cutoff{0.5f};   // MASK only
    f32                                      normal_scale{1.f};    // normalTexture.scale
    Vec4                                     base_color_factor{1.f, 1.f, 1.f, 1.f};
    Vec3                                     emissive{};   // linear: emissiveFactor x KHR_materials_emissive_strength
    f32                                      transmission{};       // KHR_materials_transmission.transmissionFactor
    bool                                     unlit{};              // KHR_materials_unlit
    std::vector<std::string>                 dropped_extensions;   // material extensions not carried, as the file names them
    std::vector<SourceTextureBinding>        bindings;
    std::vector<std::pair<std::string, f32>> scalars;
};

struct SourceImage {
    std::string     name;
    std::string     uri;        // as written in the file; empty for a bufferView image
    std::string     mime_type;
    std::vector<u8> bytes;      // the ENCODED image, loaded to prove it resolves
};

// KHR_lights_punctual, as the file states it: intensity in the file's units (a .blend arrives in
// Blender's "compat" units: W/(4 pi) for a point or spot, W/m^2 for a sun), cone half-angles in
// radians, and no range when the file leaves the light unbounded. A light shines down its node's -Z.
struct SourceLight {
    std::string name;
    LightKind   kind{LightKind::Point};
    Rgb         colour_linear{1.f, 1.f, 1.f};
    f32         intensity{1.f};
    f32         range{};                // 0: unbounded
    f32         inner_cone{};
    f32         outer_cone{0.7853982f};
};

struct SourceNode {
    std::string name;
    Trs         local;
    int         mesh{-1};
    int         light{-1};
    int         parent{-1};
};

struct SourceScene {
    std::vector<SourceMesh>     meshes;
    std::vector<SourceMaterial> materials;
    std::vector<SourceImage>    images;
    std::vector<SourceLight>    lights;
    std::vector<SourceNode>     nodes;   // flattened; a parent always precedes its children
};

}  // namespace echo::importers::mesh
