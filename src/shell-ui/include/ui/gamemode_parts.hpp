#pragma once
// W4-F5b: gamemode parts that stock levels build from several rows rather than one component. No ImGui: the
// controller and the agent layer call these.
#include <echo/document-model/carried.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <ui/names.hpp>

#include <array>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

// A land zone is a trigger volume whose enter event swaps the player's chassis. Stock: the two CEventCR
// volumes of mpl_lobby_b_combat (data/kits/combat_chassis_zones.tsv), no exit event.
enum class LandZone : u8 { Arena, Combat };
inline constexpr std::array<LandZone, 2> kLandZones{LandZone::Arena, LandZone::Combat};

std::string_view land_zone_event_name(LandZone) noexcept;   // "evt_entered_arena_land"
Symbol64         land_zone_event(LandZone);
std::string_view land_zone_object_name(LandZone) noexcept;  // the placed object's name base
std::string_view land_zone_label(LandZone) noexcept;        // its undo entry
// trigger_volume_component (one box, edited by the box-volume card and handles) with the zone's enter event.
Result<model::ComponentInstance> land_zone_component(LandZone);
// The zone a CEventCR row's enter event names; nullopt for any other row.
std::optional<LandZone> land_zone_of(const model::ComponentInstance&);

// Must-fail lever for gamemode_parts_tests: the row is made without its enter event. Production never sets it.
void set_land_zone_without_event_for_test(bool) noexcept;

// The two arena launcher scripts (CScriptCR scriptasset) the launch tubes' launchers run; they swap the body.
inline constexpr std::array<u64, 2> kArenaLauncherScripts{0xCEA83DC626035076ULL, 0x39978D1ADD3719DBULL};
bool runs_arena_launcher(const model::ComponentInstance&);

// The game's body rows a level carries undecoded (the global levels), with what each one is.
struct CarriedBodyKind {
    std::string_view type_name;
    std::string_view title;
    std::string_view about;
};
std::span<const CarriedBodyKind> carried_body_kinds() noexcept;

// F16 C6: what swaps the player's body in a level, for the Bodies section of Level Rules and the agent's
// `bodies` read. Land zones count only rows whose enter event is a land event; actors in canonical order.
struct BodySummary {
    std::vector<ActorId>                arena_land_zones;
    std::vector<ActorId>                combat_land_zones;
    std::vector<ActorId>                launch_tubes;   // actors running an arena launcher script
    std::vector<const CarriedBodyKind*> carried;        // the kinds the level carries a file of
};
BodySummary body_summary(const model::Document&, const model::CarriedSet&);

// The summary's actor counts as rows; the panel and the agent read both draw these.
struct BodyCountRow {
    std::string_view     key;
    std::string_view     label;
    std::vector<ActorId> actors;
};
std::vector<BodyCountRow> body_count_rows(const BodySummary&);

// The decoded CSkeletonResource of each model the level's load list gives one (a body, a rigged prop). Read only:
// bone data stays fixed (design decision); imported rigged cosmetics bind to these joints.
struct SkeletonJointView {
    std::string name;
    i32         parent = -1;
};
struct SkeletonView {
    u64                            model{};
    std::string                    name;
    std::vector<SkeletonJointView> joints;      // by joint index; every parent precedes its child
    std::string                    bind_pose;   // the model-space extent of the joints
    std::string                    why;         // set when the file is missing or does not decode
};
std::vector<SkeletonView> level_skeletons(const model::CarriedSet&, const std::filesystem::path& corpus, const NameTable&);
std::string               skeleton_joint_list(const SkeletonView&);   // "0 root, 1 hips<0, ...": each name and its parent

}  // namespace echo::ui
