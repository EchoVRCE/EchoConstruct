// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// A level's reflection probes as the preview's ambient-specular term reads them (BAKE design 3.2,
// packet BK13c): the cube array, one 32-B box record per probe, and the probe each placement uses.
//
// Selection [useVolumes = 0 for instances]: the nearest probe POINT to the
// instance's position, by squared distance, first row winning a tie, no blending. The engine's
// query also walks boxes and spheres only for the level-scene pass, which instances never take.
//
// Box record [ps_09.ll:2995-3030, read side only; the CPU writer was not traced]: words 0-1 are a
// snorm16 quaternion (x | y << 16, z | w << 16) that takes box-local directions to world, words
// 2-4 the probe position as f32, words 5-7 six halves: min.x | min.y << 16, min.z | max.x << 16,
// max.y | max.z << 16. The box is stored relative to the probe (BK1), which is what the shader's
// `rotate(P - pos)` against min/max expects.

#include <span>
#include <string>
#include <vector>

#include <echo/codecs/probe_choice.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/renderer/look_constants.hpp>
#include <echo/renderer/scene.hpp>

namespace echo::render {

inline constexpr u32 kNoProbe = codecs::kNoProbeIndex;
inline constexpr u32 kProbeCubeSize = 256;
inline constexpr u32 kProbeCubeMips = 9;
inline constexpr u32 kProbeCubeFaces = 6;

struct ProbeGpuBox {
    u32 words[8]{};
};
static_assert(sizeof(ProbeGpuBox) == 32);

struct ProbeScene {
    bool        active{};
    std::string why;   // why the term is black when not active

    u32 probe_count{};
    // The sidecar as shipped: probe-major, faces +X,-X,+Y,-Y,+Z,-Z, mips 0..8 inside each face,
    // BC6H_UF16. That is D3D12's subresource order for a cube array (slice = probe * 6 + face), so
    // it uploads without reordering.
    std::vector<u8>                 cube_texels;
    std::vector<ProbeGpuBox>        boxes;    // per probe
    std::vector<codecs::ProbePoint> points;   // the selection sites, in resource order
    std::vector<u32>                placement_probe;   // per SceneData placement; kNoProbe = none

    u32 placements_with_probe{};
    // k_world_ambient_spec (perframecb @32) and k_sgopts.xy (@848), from the level's look.
    LinearRgb world_ambient_spec{};
    f32       sg_rough_cutoff{};
    f32       sg_sharpness{};      // k_sgopts.zw (@856, @860): the lit backdrop template's lightmap SG specular
    f32       sg_ambient_spec{};
    f32       cubemap_offset{};
};

ProbeGpuBox pack_probe_box(const codecs::ProbeBoundingBox&) noexcept;

// Refuses (inactive, with why) an empty resource, a probe whose mip count is not 9, and a sidecar
// whose size or per-probe extents are not the 524,448-B cube layout.
ProbeScene build_probe_scene(std::span<const u8> resource, std::vector<u8> sidecar);

// The probe of every placement as the placements are numbered now; rerun after any renumbering or move.
// `stock_probe` (per placement) is a static's own SInstanceData row word and import origin: the game's lit
// PS reads its probe as LPIDX & 255 (ps_09.ll:1262, :2996, :3161). Each placement takes
// codecs::static_probe_word at its world origin, the rule the export writes; a word past the probe count
// falls back to the nearest point.
void bind_probe_placements(ProbeScene&, const SceneData&, std::span<const codecs::StockProbeWord> stock_probe = {});

// Reads k_world_ambient_spec and k_sgopts from the document's post-process settings.
bool document_probe_look(const model::Document&, ProbeScene&, std::string& why);

}  // namespace echo::render
