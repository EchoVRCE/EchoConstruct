#pragma once
// VZ4-checks (VISZONES 5.12): the checks the `vis_check` job runs on the PVS a level would ship.
//
// VIS.DYNAMIC_ESCAPES  a moving object (an indexed dynamic actor, or a spawned one: the disc in flight, a player, a
//                      launched object) reaches a point that an eye has a clear segment to, yet the shipped PVS does
//                      not draw it from that eye (its category-4 bit, then the region gate).
// VIS.TIE_WITNESS      a tied object is hidden from an eye that has a clear segment to it.
// VIS.HIDE_WITNESS     a Hide override from zone A to zone B, yet a clear segment joins A and B.
// VIS.TIE_IDLE         a tie hides the object from no eye checked; VIS.HIDE_IDLE: a Hide override with nothing
//                      tied to its target zone.
// Every witness is a superset-oracle segment: true visibility when the triangles hold every drawn surface.
#include <array>
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/visibility_resource.hpp>
#include <echo/visbuild/segment_oracle.hpp>
#include <echo/visbuild/vis_build.hpp>
#include <echo_contracts.hpp>

namespace echo::visbuild {

// One undo step each, applied by the editor (ui::apply_vis_check_fix).
enum class CheckFix : u8 {
    None,
    MakeAlways,   // actors: rule Always
    SeeZone,      // zones {from, to}: a See override
    ResetSees,    // zones {from, to}: the override goes, the derived value returns
    AddZone,      // area: a new user zone over it
};
// "vis_make_always", "vis_see_zone", "vis_reset_sees", "vis_add_zone"; empty for None.
std::string_view check_fix_id(CheckFix) noexcept;

struct CheckFinding {
    std::string                         code;
    Severity                            severity{};
    std::string                         text;
    std::string                         suggestion;   // the plain-language fix
    std::vector<ActorNameHash>          actors;
    std::vector<VisZoneId>              zones;        // SeeZone / ResetSees: {from, to}
    std::optional<std::array<Vec3, 2>>  witness;      // the eye, then the point it sees
    CheckFix                            fix{};
    Obb                                 area{};       // AddZone
};

struct CheckSettings {
    u32 eyes_per_zone{6};
    u32 reach_grid{6};       // targets (and extra eyes) per axis over the reachable box
    u32 targets_per_eye{4};  // tie targets tried from each eye that hides the object
    u32 zone_samples{4096};  // HIDE_WITNESS segment samples per override
    f32 probe_radius{0.1f};  // a spawned object's bound sphere
    u64 seed{0x76697a34};
};

// What one run cost: eyes with the same cells share a view, and each (view, target) witness is looked for once.
struct CheckStats {
    u32 eyes{}, views{}, targets{}, subjects{};
    u64 segments{};   // oracle queries
};

struct CheckControl {
    const std::atomic<bool>*      cancel{};
    std::function<void(double)>   progress;   // 0..1, from the calling thread
    CheckStats*                   stats{};
};

struct CheckFaults {
    bool no_witness{};   // never look for a witness segment (T-ESCAPE / T-WITNESS must-fail)
    bool no_idle{};      // never report an idle tie or Hide (T-WITNESS must-fail)
};
void set_check_faults(const CheckFaults&);

// `shipped` is what encode_plan built from `plan` (or the fallback); `reachable` is the plan's input box.
// Refused only when cancelled (VIS.CHECK_CANCELLED).
Result<std::vector<CheckFinding>> run_vis_checks(const VisPlan& plan, const codecs::VisibilityResource& shipped, Aabb reachable,
                                                 const SegmentOracle& oracle, const CheckSettings& = {}, const CheckControl& = {});

}  // namespace echo::visbuild
