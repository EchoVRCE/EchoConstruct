#pragma once

// IMP-Interchange (07 §3) -- authored geometry into the Document. glTF 2.0 (.gltf and .glb) and
// Wavefront OBJ, Blender-free: Blender writes these with its own exporters, so nothing here needs
// Blender installed and `no-blender-in-build` holds by construction rather than by discipline.
//
// ★★ THIS IMPORTER PRODUCES A NORMAL PROJECT. There is no origin field, no "authored" flag and no
//    second export route: the Document it writes is the same shape a stock import writes, and it
//    goes down the same one path afterwards. If something downstream needs to know a mesh came from
//    Blender, the Document is incomplete and the Document is what gets fixed.
//
// ★ THE WRITE PATH IS THE ONLY WRITE PATH. Import replays through a BulkTransaction against the
//   editing facade (03 §6), field by field, so an import cannot install a Document wholesale any
//   more than a command can.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <echo/document-model/command_stack.hpp>

namespace echo::importers::mesh {

// ── SR-AXIS-CONVENTION at the boundary (03 §2.4, 07 §3) ─────────────────────────────────────────
//
// ★★ THE CONVERSION IS A ROTATION AND IT IS CHECKED TO BE ONE. `03` §2.4's kill-list rule is
//    *never negate a world axis to fix a view-space bug*: a negation is a REFLECTION, its
//    determinant is -1, and it silently reverses triangle winding and the handedness of every
//    tangent frame while leaving every count, extent and bounding box looking correct. So the
//    basis is expressed as a 3x3 matrix whose determinant is asserted to be +1 before it is used,
//    and a reflection is unrepresentable through this enum rather than merely discouraged.
enum class SourceBasis {
    // The editor's own convention, and glTF's: +Y up, right-handed, metres. The glTF specification
    // FIXES this, so a .gltf/.glb needs no conversion at all -- which is what "glTF-compatible" in
    // 03 §2.4 buys.
    YupRightHanded,
    // Blender's world basis: +Z up, +Y forward, right-handed. The conversion to the editor basis is
    // Rx(-90 deg): (x, y, z) -> (x, z, -y). MEASURED against Blender 5.0.1's own glTF exporter
    // (tests/blender/triaxial_separate.gltf: Blender-local x[-0.6,0.5] y[-0.1,2] z[-0.1,3] exports
    // as glTF x[-0.6,0.5] y[-0.1,3] z[-2,0.1]), not read off a wiki.
    ZupRightHanded,
};

// Row-major 3x3. Small enough to pass by value and worth being explicit about, because this is the
// object 03 §2.4's rule is actually about.
struct Basis3 {
    f32 m[9]{1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f};
};

Basis3 basis_matrix(SourceBasis) noexcept;
f32    basis_determinant(const Basis3&) noexcept;

// Point, direction and tangent conversion. `unit_scale` multiplies POSITIONS only: a direction is
// not a length, and scaling one is how normals stop being unit vectors.
Vec3 convert_point(const Basis3&, f32 unit_scale, Vec3) noexcept;
Vec3 convert_direction(const Basis3&, Vec3) noexcept;
// The tangent's w is the bitangent sign and is a property of the UV parameterisation, not of the
// world basis -- so it is CARRIED, never converted. See `MeshImportReport::mirrored_tangents`.
Vec4 convert_tangent(const Basis3&, Vec4) noexcept;
// M * TRS * M^-1 for a signed-permutation M. A node pose converts as a similarity transform; doing
// the translation alone leaves every rotated child in the wrong orientation.
Trs  convert_trs(const Basis3&, f32 unit_scale, const Trs&) noexcept;

// ── The source ──────────────────────────────────────────────────────────────────────────────────
struct InterchangeSource {
    std::filesystem::path file;

    // ★ REQUIRED FOR OBJ, IGNORED FOR glTF, AND THAT ASYMMETRY IS THE FORMAT'S NOT OURS. glTF
    //   DECLARES its basis and its unit, so honouring a caller's override there would let a mistake
    //   silently rotate a conforming file. OBJ declares NEITHER, so there is nothing to read and a
    //   default would be a guess -- `import_interchange` refuses an OBJ whose basis is unset rather
    //   than assuming one (07 §3, "refuse rather than infer").
    std::optional<SourceBasis> basis;

    // Source length unit expressed in metres. glTF fixes this at 1.0 and the field is ignored
    // there, exactly as `basis` is. Must be finite and > 0.
    f32 unit_scale{1.0f};

    // The name the imported content is authored under. Actor and resource names are derived from
    // it and from the source's own object names, so two imports of two files never collide.
    std::string prefix;
};

// ── The report. Every figure is a numerator whose denominator is beside it. ──────────────────────
struct MeshImportReport {
    std::string source_format;      // "glb", "gltf" or "obj"
    std::string basis_applied;      // "identity (Y-up)" or "Rx(-90) Z-up -> Y-up"
    f32         basis_determinant{};

    std::size_t nodes_present{};
    std::size_t nodes_with_geometry{};
    std::size_t meshes_present{};
    std::size_t meshes_imported{};
    std::size_t primitives_present{};
    std::size_t primitives_imported{};
    std::size_t materials_present{};
    std::size_t materials_imported{};
    std::size_t images_present{};
    // Images that became a `ResourceKind::Texture` resource with a full mip chain. The remainder
    // are named individually by a Blocking diagnostic; there is no silent shortfall.
    std::size_t images_imported{};
    std::size_t textures_created{};
    // ★ THE ROLE SPLIT, PUBLISHED. An image's format is chosen from the material INPUT it is bound
    //   to, never from the image itself -- so the two counts below are the visible consequence of
    //   that rule and a regression in it moves them.
    std::size_t textures_colour{};
    std::size_t textures_noncolour{};

    std::size_t vertices{};
    std::size_t triangles{};
    std::size_t actors_created{};
    std::size_t components_created{};
    std::size_t resources_created{};

    // ★★ VERTICES WHOSE TANGENT.w IS -1 -- COUNTED AND CARRIED, NOT "CORRECTED". The frozen
    //    contract says `.w must be +1 (SR-MESH-TANGENT-W) or the mesh renders black`
    //    (design/contracts/echo_contracts.hpp:414). That id appears in NO registry row and in NO
    //    recon document -- one grep hit, the comment itself -- and the SHIPPED CORPUS SAYS THE
    //    OPPOSITE: 237,458 of 286,052 tangent vertices over 855 mesh rows in 400
    //    CGInstancedModelResource files carry w == -1 [MEASURED: blender_import_tests phase A].
    //    The same scan shows |xyz| == 1 on 286,052/286,052 and |xyzw| == 1 on 0/286,052, so the
    //    fourth component IS a bitangent sign and not a packed quaternion -- the reading is not in
    //    doubt. So this importer CARRIES w faithfully and publishes the count. Flattening w to +1
    //    would flip the handedness of every mirrored UV island's tangent frame, which is a normal
    //    map lit from the wrong side: invisible in every count and obvious only in the picture.
    //    ESCALATED, not adapted to (13 §7).
    std::size_t mirrored_tangents{};
    // Lightmap UVs (lightmap_uv.hpp): meshes whose set was generated here, and meshes left without
    // one because the unwrap could not chart them (the bake projects a chart; named by IMP.MESH.NO_LIGHTMAP_UV).
    std::size_t meshes_lightmap_uv_generated{};
    std::size_t meshes_without_lightmap_uv{};

    Aabb world_bounds{};
};

// Reads the file, converts at the boundary, and replays the result into the document through a
// time-sliced BulkTransaction. A Blocking diagnostic names the FILE and the failure; a partial
// silent import is not a possible outcome (07 §3).
Result<MeshImportReport> import_interchange(model::CommandStack&, const InterchangeSource&);

// The components `import_interchange` authors on one placed static mesh (transform, static model,
// frustum and occlusion cull, level AABB), as values an E1 ActorTemplate can carry. `asset` names
// the mesh resource; `assetindex` is left at 0 for the export's placement stage to derive.
Result<std::vector<model::ComponentInstance>> static_mesh_components(ResourceNameHash mesh,
                                                                    const Aabb& local_bounds);

// "Movable (scripts can move it)": the stock shape of a script-movable model. The root is a bare
// CTransformCR (staticactor 0), the graph's target; each part is a child actor carrying a transform,
// CInstanceModelCR on `mesh`, frustum and occlusion cull and a bounding sphere. Parts are parented
// to the root through the actor table, which is what moves them with it.
Result<std::vector<model::ComponentInstance>> movable_root_components();
Result<std::vector<model::ComponentInstance>> movable_mesh_components(ResourceNameHash mesh);
// The LightMaskBitFlags of the CInstanceModelCR movable_mesh_components writes: which light groups reach a movable.
inline constexpr u32 kMovableLightMaskBitFlags = 256;

// ── THE SEAMS THIS IMPORTER DEFINES AND DOES NOT CROSS ──────────────────────────────────────────
//
// A level needs more than triangles to be PLAYABLE. Everything below is a seam this packet meets
// but does not implement, stated as: what the next owner consumes, what it produces, and the ONE
// unmeasured fact that is actually blocking. No stub is declared for any of them -- a declared
// function nobody implements is a link error waiting to be committed, and a declared function that
// returns a default is worse.
//
// 1. COLLISION -- and there are TWO systems that never call each other. `CollisionIntentBody`
//    (frozen contract) is per-object: `{ source_mesh, flags_word, walkable }`. This importer
//    already provides `source_mesh`: every imported mesh is a `ResourceKind::Mesh` resource with an
//    authored `ResourceNameHash`, so an intent can name one without any new plumbing.
//    ★ SHIPPING ONE OF THE TWO SILENTLY KILLS THE OTHER. CBVH (Embree) serves the static raycast
//      path and CPhData (triangle mesh) serves the solver bodies; a level needs both.
//    ★ WHAT BLOCKS IT HERE: `flags_word` is the channel/profile and the frozen contract says it is
//      AUTHORED, not hardcoded. Its vocabulary has NOT been censused in this packet, and an
//      invented channel is a level whose players fall through one surface and stick to another.
//      The measurement is the same shape as this packet's phase-B recipe census: histogram the
//      shipped channel words over the actors that carry collision, conditioned on that population.
//
// 2. DERIVED RESOURCES -- BAKE them, do not carry them (04 §3, 07 §2.1). `LightingIntentBody`,
//    `ProbeSetBody` and `NavIntentBody` are all frozen-contract types and all of them are DECLARED
//    BY the Document, so `BakeStage::declared_by` decides emission. This importer produces the two
//    inputs a lighting bake needs and cannot produce the third:
//      * geometry with a lightmap UV set -- the source's when it is valid, otherwise unwrapped at
//        import (lightmap_uv.hpp); `IMP.MESH.NO_LIGHTMAP_UV` names a mesh the unwrap cannot chart.
//      * world bounds -- `MeshImportReport::world_bounds`, from which an enclosing
//        `IrradianceVolume` is a derivation rather than a guess.
//      * LIGHTS. glTF carries punctual lights only under `KHR_lights_punctual`, which this reader
//        does not implement, so `LightingIntentBody::lights` would be EMPTY -- and an irradiance
//        volume with no lights bakes black. Authoring the volume without the lights would produce
//        a Document that looks complete and bakes a dark level, which is why it is not authored.
//
// 3. SPAWN POINTS AND GAMEMODE -- `src/scripting/` is being built in parallel and owns the rules;
//    this is the seam, not their implementation.
//    ★ THE SEAM IS `model::GamemodeConfig`, WHICH ALREADY EXISTS IN THE FROZEN CONTRACT, AND IT IS
//      REACHED THROUGH `DocumentEditor::set_gamemode`. Nothing new is needed for the two lanes to
//      meet, and that is the point: the interchange importer does NOT call `set_gamemode`, so an
//      authored map's gamemode is whatever the scripting lane writes, exactly as it would be for a
//      map built from primitives. There is no "was this from Blender?" branch to add.
//    ★ WHAT THIS IMPORTER OWES THAT SEAM, and it is a naming contract rather than an interface: a
//      spawn point is an ACTOR, and an actor's identity is `rad_hash(name)`. Every actor this
//      importer creates is named `"<prefix>/<source object name>"`, uniquified with a numeric
//      suffix on collision -- so a Blender object called `spawn_blue_0` becomes the actor
//      `"<prefix>/spawn_blue_0"` and the scripting lane addresses it by that nodeid. The prefix is
//      the caller's (`InterchangeSource::prefix`), never derived from the file name, so two
//      imports into one document cannot collide and neither can be identified by its origin.
//    ★ WHAT IS NOT DECIDED: whether a spawn point is a bare actor with a marker component or an
//      actor carrying a specific CR type. That is the scripting lane's call and this header will
//      not pre-empt it.
//
// 4. THE EXPORT PATH -- and this is the one that is genuinely missing rather than merely deferred.
//    ★ `src/codecs` HAS A CGInstancedModelResource DECODER AND NO ENCODER. `MeshResourceReader`
//      decodes the header + GPU sidecar pair; nothing in this tree turns a `model::MeshBody` back
//      into those bytes, and `src/assembler/assemble.cpp` has no stage that emits a mesh artifact
//      at all (it emits the level shell, the component space, the actor table and the CR tables).
//      So an authored mesh reaches the Document -- which is what this packet delivers -- and stops
//      there. That is a codecs/assembler packet, not an importer one, and it is on the critical
//      path of gate (c).
//    ★ TEXTURES stop at the same seam for a different reason: the binding is authored BY INPUT
//      NAME (which is the part a format flag can never tell you) and the `TextureBody` it names
//      needs BC compression and mip generation. `IMP.TEXTURE.NOT_COMPRESSED` names the file.
//    ★ SHADERSETS come from the stock palette (07 §6) and are imported as project content by
//      `F0-RefGraph`'s browser, not minted here.


}  // namespace echo::importers::mesh
