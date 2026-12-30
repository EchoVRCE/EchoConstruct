#pragma once
// The visibility planner and encoder (VISZONES 5.3-5.6, 5.8, 5.9, 6.1). plan_visibility resolves the zones, the
// sees relation and every object's rule; decide is the per-bit statement of 5.6; encode_plan writes the PVS a
// word at a time (32 objects per mask operation), runs the self-check C1-C5 and refuses on any failure, after
// which the caller ships all_visible_safe. The word path is held equal to decide by T-ENC.
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <echo/codecs/visibility_resource.hpp>
#include <echo_contracts.hpp>
#include <echo/visbuild/coverage.hpp>
#include <echo/visbuild/sight_lines.hpp>

namespace echo::visbuild {
inline constexpr u32 kVisBuildVersion = 1;

using model::kVisStockZoneBit;
using model::VisObjectRule;
using model::VisRuleKind;
using model::VisSees;
using model::VisSeesOverride;
using model::VisStockZoneEdit;
using model::VisUserZone;
using model::VisZoneId;
using model::VisZoneMode;
using model::VisZoneModel;

enum class ObjectOrigin : u8 { Stock, Named, Added };   // Stock = positive proof (5.5); Named = a VisEditFact names it
struct BuildObject {
    u8                 category{};    // 0, 4 or 6
    u32                index{};       // exported index
    ActorNameHash      actor{};       // 0 = no owning actor
    Obb                bounds{};      // world, union over LODs
    f32                bounds_margin{};   // how far `bounds` reaches past what is drawn, on every side
    ObjectOrigin       origin{};
    bool               dynamic{};
    bool               open{};
    bool               still{};       // placed for good and always drawn as placed: its bounds say which zones it stands in
    std::optional<u32> stock_index;   // when origin == Stock
};
struct BuildInputs {
    const codecs::VisibilityResource* stock{};     // carried PVS; nullptr only for VZ9 (Rules-only, no stock zones)
    codecs::ExportedCounts             counts;
    codecs::VisibilityRemap            remap;      // 5.5a producer output; open_every_cell honoured
    bool                               foreign_world{};
    std::vector<BuildObject>           objects;    // sorted (category, index, actor)
    const VisZoneModel*                zones{};    // never null
    std::span<const VisObjectRule>     rules;
    Aabb                               reachable{};// before margin
    // Where a moving actor can go, before margin: the level without the zone boxes, so a zone grown to hold a
    // mover does not grow the area it must hold. Unset: reachable.
    std::optional<Aabb>                roam;
    // Nobody gets to a place the level's own zones leave out: no filler is needed, and none switches the level's own
    // culling off. The level's moving objects keep the bits the game gave them.
    bool                               reach_as_stock{};
    // The user drew zones and hid some, no more: the level's own regions still say where moving things are drawn.
    bool                               regions_as_stock{};
    // Automatic culling: the space outside the drawn zones is split into zones too, and `walls` decide which zones
    // see each other. Off, neither field is read.
    bool                               automatic{};
    std::vector<OracleTriangle>        walls;
};
enum class RegionPolicy : u8 { Stock, AllOnesWithCatchAll };   // production: AllOnesWithCatchAll (R18)
struct BuildOptions {
    bool             dynamic_auto_baked{false};   // S2 test option
    bool             open_as_baked{false};        // S2 test option (m1)
    bool             coverage{true};              // S2 sets false
    RegionPolicy     regions{RegionPolicy::AllOnesWithCatchAll};
    CoverageSettings cover{};
    u32              max_volumes{1024};
    u64              max_cells{4096};
    u32              max_cuts{256};              // volumes that cutting the level's own cells may add
    u64              max_bytes{32ull << 20};
    u32              max_auto_zones{128};
    u32              max_regions{2048};           // VZ0: 12-bit region packing across loaded levels; the catch-all counts
};
enum class ZoneKind : u8 { Stock, User, Fill, Slab };
enum class SeesSource : u8 { Self, Override, StockBits, Adjacent, Default, Computed };   // Computed: walls hide it
// One volume of the file: a whole zone, or a part of it cut out along the user's zones.
struct PlanPiece {
    codecs::VisibilityBox  box{};
    codecs::VisibilityGrid dims{1, 1, 1};
    codecs::VisibilityGrid from{0, 0, 0};   // the cell of the uncut zone where the piece starts, or lies in
    u64                    first{};         // its first cell, counted within the zone
    std::vector<u32>       held_by, meets;  // its own zone when that is a rule zone, and the user's zones that hold or meet it
};
struct PlanZone {
    VisZoneId              id{};
    ZoneKind               kind{};
    VisZoneMode            mode{};
    codecs::VisibilityBox  box{};
    codecs::VisibilityGrid dims{1, 1, 1};   // before cutting
    bool                   geometry_as_carried{};
    u32                    stock_volume{~0u};
    u64                    stock_first_cell{};
    u64                    first_cell{};
    u64                    cells{};
    std::string            name;
    // In file order. Empty for a user's zone drawn among the level's own: those are cut along it instead.
    std::vector<PlanPiece> pieces;
};
enum class Resolved : u8 { Baked, Always, Zones };
struct PlanObject {
    BuildObject      obj;
    Resolved         rule{};
    std::vector<u32> tie, located, centre_in;   // plan zone indices
    // The user's zones a still object without a rule stands in, when they hold all of it: hiding every one of them
    // hides the object, whatever its rule resolved to.
    std::vector<u32> rooms;
    bool             sticks_out{};   // of the zones it stands in; worked out only when one of the level's own is hidden
};
struct Finding {
    std::string                code;
    Severity                   severity{};
    std::string                text;
    std::vector<ActorNameHash> actors;
    std::vector<VisZoneId>     zones;
};
struct VisPlan {
    std::vector<PlanZone>      zones;
    u32                        rule_zones{};   // stock, user and automatic zones
    std::vector<u8>            sees;           // rule_zones², [from*rule_zones + to]
    std::vector<SeesSource>    sees_source;
    std::vector<PlanObject>    objects;        // one or more per category 0/4/6 row, sorted (category, index, actor)
    codecs::VisibilityResource baked;          // remap_visibility(*stock, remap); empty when stock == nullptr
    std::array<codecs::VisibilityCategory, codecs::kVisibilityCategories> categories{};
    u32                        string_words{};
    u32                        shadow_lights{};
    std::vector<Finding>       findings;
    RegionPolicy               regions{};
    bool                       covered{};      // filler closes the gaps between the zones
    codecs::ExportedCounts     exported;       // for C1
    std::vector<u64>           vacated_cells;  // carried cells the remap opened (listed a vacated row, or all), for C4
};
Result<VisPlan> plan_visibility(const BuildInputs&, const BuildOptions&);
// 5.6 for one object (an index into plan.objects) in one cell of one plan zone.
bool decide(const VisPlan&, u32 zone, u64 cell_in_zone, u32 object) noexcept;
// Any row of the output layout: categories 0/4/6 OR decide over the row's objects; lights (1, 2) and category 5
// take the remap in Baked cells and 1 elsewhere; category 3 is 1 (AllOnesWithCatchAll) or the remap (Stock).
bool decide_row(const VisPlan&, u32 zone, u64 cell_in_zone, std::size_t category, u32 index) noexcept;
Result<codecs::VisibilityResource> encode_plan(const VisPlan&, const BuildOptions&);   // word path + C1-C5
// C1-C5 on a built resource; empty when it passes, otherwise "Cn: what failed".
std::string self_check(const VisPlan&, const BuildOptions&, const codecs::VisibilityResource&);
std::vector<u32> zones_at(const VisPlan&, Vec3 p);
std::string_view sees_source_name(SeesSource) noexcept;
// 5.4 row 4: two zone boxes that meet or lie within 1 cm of each other.
bool zones_adjacent(const Obb&, const Obb&) noexcept;
// S2: the remap that reproduces the carried PVS: instance_source = 0..n-1 (n = carried cat-6 count), everything else empty.
codecs::VisibilityRemap identity_remap(const codecs::VisibilityResource& carried);

// Must-fail levers (VISZONES 7.3) for the planner and encoder.
struct BuildFaults {
    bool adjacent_overrides_stockbits{};   // 5.4 rows 3 and 4 swapped
    bool sees_default_hidden{};            // 5.4 row 5 hides
    bool stockbits_inverted{};             // 5.4 row 3 inverted
    bool hide_override_ignored{};          // the Baked hide branch never fires
    bool baked_edited_drops_union{};       // edited Baked zone loses U_Z
    bool rules_ignores_unlocated{};        // RuleBit drops L(o) == empty
    bool light_closed_nonbaked{};          // lights read 0 outside Baked cells
    bool shadow_zero_nonbaked{};           // shadow strings empty outside Baked cells
    bool tie_ignored{};                    // Zones rules resolve Always
    bool dangling_tie_hides{};             // a tie naming no live zone keeps hiding
    bool dynamic_baked{};                  // dynamic stock objects resolve Baked
    bool custom_baked{};                   // added objects resolve Baked
    bool no_catchall_region{};             // the built PVS omits the catch-all region
    bool regions_stock_bits{};             // category 3 keeps the remap's bits
    bool skip_selfcheck{};                 // encode_plan skips C1-C5
    bool catch_all_only_when_grown{};      // C4 wants the catch-all only when category 3 grew (the VZ9 gap)
};
void set_build_faults(const BuildFaults&);

}  // namespace echo::visbuild
