#pragma once

// The level's reflection-probe set (REFLECTIONS_PLAN 4.3): where each cube is captured and the box its
// reflections are parallax-corrected against. The document carries an authored set as a
// ReflectionProbeSet resource (a ProbeSetBody); with none, the level's stock resource is the set.
// No origin flag: a set equal to stock_probe_set(base) ships base's tables byte for byte (D6).
//
// author_probe_tables writes the level's CGReflectionProbeResource tables from a set (RP0 byte map).

#include <array>
#include <atomic>
#include <span>
#include <string>
#include <vector>

#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/document-model/document.hpp>

namespace echo::bakes {

// probes[i] captures at probes[i].position and reflects against parallax[i], a world-space box.
struct ProbeSet {
    std::vector<ProbeSpec> probes;
    std::vector<Obb>       parallax;   // parallel to probes
};
bool same_bits(const ProbeSet&, const ProbeSet&);

// Stock bounding-box rows differ per probe (arena: 13 boxes over 22 probes), so each probe keeps its own.
ProbeSet stock_probe_set(const codecs::ReflectionProbeResource&);

ResourceNameHash probe_set_resource_name();
const model::ProbeSetBody* document_probe_set(const model::Document&);   // null: the stock set
model::ProbeSetBody        probe_set_body(const ProbeSet&);
ProbeSet                   probe_set_from_body(const model::ProbeSetBody&);
ProbeSet                   probe_set_of(const BakeInputs&);   // the set gather resolved
// "Add reflection probe here": the set plus a probe at `position`, last. It reflects against the box of the
// nearest probe whose box holds it, else a cube kAddedProbeHalfExtent around it. Refuses a non-finite
// position and a set already at kMaxReflectionProbes.
inline constexpr f32 kAddedProbeHalfExtent = 10.f;
Result<ProbeSet>           with_probe_at(ProbeSet set, Vec3 position);

// Fit and coverage run on a worker: they publish how far they are and stop, refusing BAKE.CANCELLED,
// soon after cancel is set.
struct ProbeProgress {
    std::atomic<f32>  fraction{0.f};
    std::atomic<bool> cancel{false};
};

inline constexpr std::size_t kMaxFittedProbes = 64;
struct FitParams {
    f32 spacing{6.f};          // candidate grid over the static AABB
    f32 clearance{1.f};        // a candidate this close to any surface is not open space
    f32 reach{50.f};           // a back face within this distance on any of the 14 rays: inside solid
    f32 min_separation{3.f};   // farthest-point pick stops when no candidate is farther than this
    f32 parallax_margin{0.5f}; // parallax box = static AABB grown by this
    std::size_t max_probes{kMaxFittedProbes};
};
// Candidates: a grid over the static bounds plus a lattice down each PVS volume, so a narrow playable
// tube still has some. Probes go first where they bring the most statics probe_coverage judges within
// kFarFromProbeMetres, then farthest-point spread fills the rest of max_probes.
// Deterministic: the same inputs give the same set bit for bit. An empty level gives an empty set.
Result<ProbeSet> fit_probe_set(const BakeInputs&, const FitParams& = {}, ProbeProgress* = nullptr);

// RP0 4.2. A set equal to stock_probe_set(base) returns base itself, whose bytes re-encode as they were
// (D6). Any other set is written from mapped fields only: point i {position, i}; bounding box i {rot,
// probepos, the box's corners relative to probepos, normalizations 0}; mipcount 9; gpuoffset i cubes;
// descriptors {32, 0, 1}; no spheres. Influence boxes are kept, re-authored field by field, only when
// every capture position is base's (RP0 4.1: until G-P9 arm P3 settles them); a fitted set carries none.
// Refuses: more than kMaxReflectionProbes probes, a probe without its parallax box, probe i not at row i,
// a non-finite or non-unit value, a corner at or past the f16 limit, and base spheres it would keep.
struct ProbeTableOptions {
    bool force_authored{};      // G-P9 maps B and B': author even a set equal to base's
    bool keep_stock_boxes{true};
    // false: refuse a probe numbered out of row order, a negative or past-f16 box, a non-unit box rotation and stock
    // influence spheres, instead of renumbering, mirroring or clamping the box, normalising the rotation, or not
    // keeping the spheres' volumes.
    bool heal{true};
};
Result<codecs::ReflectionProbeResource> author_probe_tables(const ProbeSet&, const codecs::ReflectionProbeResource& base,
                                                            const ProbeTableOptions& = {});

// The 32-B "Probe Box Buffer" record the engine derives from bounding-box row i at load,
// under an identity level matrix: snorm16 quaternion (truncated), f32 position, f16 corners
// (truncated). The quaternion is quat_from_matrix(rot), whose sign convention RP0 did not pin, so records
// compare tables with each other, not with captured GPU memory.
using ProbeGpuRecord = std::array<u32, 8>;
ProbeGpuRecord probe_gpu_record(const codecs::ProbeBoundingBox&);
u16 f16_truncated(f32);   // the engine's rebias: no rounding; |x| >= 65536 is inf, |x| < 2^-15 is 0

enum CoverageKind : u32 {
    kProbeInsideSolid = 1,     // subject: probe; metres: the share of rays that met a back face
    kProbeOutsideLayout = 2,   // subject: probe; metres: distance outside the static AABB
    kStaticFarFromProbe = 3,   // subject: instance; metres: its selected probe to its world bounds
    kStaticOutsideParallax = 4,// subject: instance (bounds centre outside its probe's box); metres: as above
    kNoProbes = 5,             // subject: number of statics; metres: 0
};
struct CoverageIssue { u32 kind{}; u32 subject{}; f32 metres{}; };
inline constexpr f32 kFarFromProbeMetres = 12.f;
// Plan 4.3 said 20 %; six of the 22 probes the engine's tool placed on arena meet 28-34 % back faces,
// and a probe inside a solid meets all of them.
inline constexpr f32 kInsideSolidBackFraction = 0.5f;
// A static is far when its selected probe (by placement origin) is more than kFarFromProbeMetres from
// its world bounds, else outside when its bounds centre lies outside that probe's parallax box.
// With the level's own set, only new statics are checked: unmoved ones keep the probe byte the
// engine's tool chose, which the nearest rule does not predict. A level static whose bounds lie outside
// every PVS volume (BakeInputs::playable) is scenery nobody reaches and is never "far"; new statics are
// always judged, since an added room extends where players go.
// Instance subjects index BakeInputs::instances. Empty when the set covers the layout.
Result<std::vector<CoverageIssue>> probe_coverage(const ProbeSet&, const BakeInputs&, ProbeProgress* = nullptr);
// One Warning per kind present, naming counts and offering "Place probes automatically".
std::vector<Diagnostic> coverage_warnings(std::span<const CoverageIssue>);

}  // namespace echo::bakes
