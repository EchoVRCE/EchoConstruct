// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#include <echo/renderer/frame_graph.hpp>

namespace echo::render {
namespace {

// ★★★ EVERY EMPTY ROW CARRIES THE MEASUREMENT THAT KEEPS IT EMPTY, NOT AN APOLOGY.
//
//     The six fall into two kinds and the difference matters, so it is stated rather than
//     blurred into "not done yet":
//       * THREE are blocked on a shader nobody has extracted -- `bloom`, `tonemap`, `grade`. The
//         containers exist (1,758 unique; 135 disassembled); this is a tractable read.
//       * THREE are blocked on arithmetic nobody has traced in a shader that IS on disk --
//         `cull/light-bin`, `shadow`, `decals`. Unread work, not a wall.
//     `forward-opaque` is FILLED and still incomplete: its GI term has its arithmetic and cannot
//     run, and its own blocker is `GiBlocker` in baked_gi.hpp.
//
//     A reason that goes stale must fail a test rather than age into a fact, so
//     `tests/preview_main.cpp` requires every EMPTY row to carry one and every FILLED row not to.
// ★ NOT "the curve is unknown". It is decoded and evaluated -- `look_constants.hpp` carries A, B,
//   C, D, W per level and E/F from `SetFromFSEffectSettings`. What is missing is the
//   ENGINE'S PASS: these two slots are reserved for ps817 and ps819, and neither has been
//   extracted (0 of 105 disassemblies READ any of the 11 post fields -- they are declared in all
//   105, which is why a grep would have said 105 of 105). What this project CAN evaluate runs
//   inside `display-resolve` behind `--look`; putting it here would claim the engine's pass was
//   reproduced when what runs is this project's own transcription of it.
constexpr std::string_view kEnginePassNotExtracted =
    "the engine's own pass is not known. The chain this project can evaluate runs in display-resolve "
    "behind --look; filling this slot with it would claim the engine's pass";

constexpr std::string_view kUntraced =
    "readable, not read. The cluster walk (gLightTable, gRawBufferTable) is present in ps_09.ll "
    "and has not been traced. Unread work, not a wall -- and 0 of 1,024 clustered-light slots are "
    "populated in the offline arena frame, so the baseline frame runs zero active punctual lights";

constexpr std::string_view kDecalsUntraced =
    "readable, not read. The gDecalTable loop is present in ps_09.ll and has not been traced. "
    "Unread work, not a wall";

// The order is `05` §3's, verbatim. `tests/preview_main.cpp` compares this table against that
// sentence, so a reordering or a dropped slot fails a test rather than drifting quietly.
constexpr StageInfo kStages[kStageCount] = {
    {Stage::CullLightBin,   "cull/light-bin", "9 compute dispatches",       "",                        kUntraced,       StageState::Empty,  0, 0, 0.f},
    {Stage::Shadow,         "shadow",         "shadow map",                 "sun cascades (4-moment maps) when the primary light casts them", "", StageState::Filled, 0, 0, 0.f},
    {Stage::DepthPrepass,   "depth-prepass",  "depth prepass",              "actor markers",           "",              StageState::Filled, 0, 0, 0.f},
    // ★ FILLED AND STILL INCOMPLETE, WHICH `holds` HAS TO SAY. Baked GI runs for 4-slice and 5-basis
    //   levels: LIGHTUV.z is the SI instance's word8 and the row comes from its bake id (lightmap_scene.hpp).
    {Stage::ForwardOpaque,  "forward-opaque", "forward opaque + baked GI",  "level meshes; 4-slice or 5-basis baked GI per placement lightmap row, unbaked placements N.V-shaded", "", StageState::Filled, 0, 0, 0.f},
    {Stage::Decals,         "decals",         "decal pass",                 "",                        kDecalsUntraced, StageState::Empty,  0, 0, 0.f},
    {Stage::Translucent,    "translucent",    "translucents/particles",     "editor overlay lines",    "",              StageState::Filled, 0, 0, 0.f},
    // The fog is a tail inside each forward PS, not a pass; ps806 is INFERRED to be the fog lights' air light.
    {Stage::Fog,            "fog",            "perframe fog tail",          "distance and height fog in every forward PS from the level's fog rows, identity ramp; not the fog lights' air light (unextracted)", "", StageState::Filled, 0, 0, 0.f},
    {Stage::Bloom,          "bloom",          "bloom chain",                "fs_bloom, fs_downsample, 17-tap Gaussian x bluriterations, upscale, when the bloom option is on", "", StageState::Filled, 0, 0, 0.f},
    {Stage::Tonemap,        "tonemap",        "ps817",                      "",                        kEnginePassNotExtracted, StageState::Empty,  0, 0, 0.f},
    {Stage::Grade,          "grade",          "ps819 grade + hw sRGB",      "",                        kEnginePassNotExtracted, StageState::Empty,  0, 0, 0.f},
    {Stage::DisplayResolve, "display-resolve","display resolve",            "sRGB encode only",        "",              StageState::Filled, 0, 0, 0.f},
    {Stage::Blit,           "blit",           "swapchain blit",             "copy to backbuffer",      "",              StageState::Filled, 0, 0, 0.f},
};

}  // namespace

std::span<const StageInfo> stage_template() noexcept { return kStages; }

}  // namespace echo::render
