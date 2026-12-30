#pragma once
// FW-VOLUMES (FEATURES_MASTER_DESIGN 2.2, 3.1): one table of every kind of volume. The Add menu's Volume... rows, the
// agent's `create {volume}` source and `volume_kinds` read kind, the from-scratch defaults and the not-offered rows all
// come from data/objects/volume_kinds.tsv. A placed volume's kind is read only from its feature_origins record.
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo_contracts.hpp>
#include <ui/evidence_gate.hpp>

namespace echo::ui::volumes {

enum class Base : u8 { Component, Scripted, Route, Path };
enum class ShapeSet : u8 { Box, Sphere, BoxOrSphere, None };
struct VolumeKind {
    std::string key, label, icon, description;
    Base        base{};
    std::string component;   // full CR type with suffix; empty for Route
    std::string starter;     // Scripted and Path: a starters.tsv key
    std::string route;       // Route: "reverb_zone" | "culling_zone" | "land_zone_arena" | "land_zone_combat" | "capture_point"
    ShapeSet    shapes{ShapeSet::Box};
    Vec3        half_size{2.f, 2.f, 2.f};
    std::vector<std::pair<std::string, std::string>> defaults;
    evidence::Evidence evidence{evidence::Evidence::Verified};
    std::string ingame;      // the IG id that names its check (data/evidence/ingame_checks.tsv); informational
    std::string why;
    bool        offered() const { return evidence::offered(evidence); }
};
Result<std::vector<VolumeKind>> parse_volume_kinds(std::string_view tsv);
std::span<const VolumeKind> volume_kinds();
const VolumeKind*           volume_kind(std::string_view key);
Result<model::ComponentInstance> scratch_component(const VolumeKind&);   // VOLKIND.NO_EMITTER when no emitter
// The kind an existing actor was placed as, read ONLY from its feature_origins record (gate "volume:<key>"): the
// kind key, the graph the placement made, and for a Path its group and index. nullopt for an actor with no volume
// record, whatever its components or graph look like. O(log records).
// Addition (FWR-1): of several volume records on one actor (a rebuilt Push zone match on a Path zone), the one with a
// path group wins, then the first by gate.
// Addition (FWR-40): records of more than one kind and no path group mean the kind is not known: key is empty and
// candidates holds each recorded kind's key, by gate. No kind's needs rows or fixes apply to it.
struct PlacedKind { std::string key; std::string graph; u64 group{}; u32 index{}; std::vector<std::string> candidates; };
std::optional<PlacedKind> volume_kind_of(const model::Document&, const model::Actor&);
// The kind's label, or "Volume (kind not known): could be A, B or C" by the candidates' labels.
std::string placed_label(const PlacedKind&);
// A placed push path: its zones in index order and its points re-derived by the 2.2 layout rule. nullopt when the
// group has no live zone. O(zones log records).
struct PlacedPath { u64 group{}; std::vector<ActorId> zones; std::vector<Vec3> points; std::vector<u32> gaps; };
std::optional<PlacedPath> placed_path(const model::Document&, u64 group);
// FW-VOLUMES registers RowGateRegistration{"volume", ...}: the evidence of a volume_kinds row by key.

// Interface additions (FWR-1; FW-VOLUMES.md lists them).
inline constexpr std::string_view kGatePrefix = "volume:";
inline constexpr std::size_t      kPathMaxPoints = 64;
std::string gate_of(std::string_view kind_key);   // "volume:<key>"
// Loads `data_dir`/objects/volume_kinds.tsv; volume_kinds() calls it once with the editor's data folder.
Status load_volume_kinds(const std::filesystem::path& data_dir);
// Why a row is greyed: empty while offered(), else the kind's `why`.
std::string not_offered_why(const VolumeKind&);
// The 2.2 path layout rule, pure: zone n's box (world centre, rotation, half size) for segment n of `points`. The world
// is Y-up (FWR-24 erratum): local +Y is world up made square to the segment, so half_up is the box's height and
// half_across (h) lies flat.
// VOLKIND.PATH.SHORT for fewer than 2 points or two coincident consecutive points, VOLKIND.PATH.LONG past 64.
Result<std::vector<Obb>> path_zone_boxes(std::span<const Vec3> points, f32 half_up, f32 half_across);
// The rule read back: points from the zones' world boxes in segment order (a missing zone is std::nullopt). A point
// where zone n's +X face and zone n+1's -X face do not meet is their midpoint and its index goes in `gaps`.
struct PathPoints { std::vector<Vec3> points; std::vector<u32> gaps; };
PathPoints path_points_of(std::span<const std::optional<Obb>> zones);
// A zone's world box: its first CEventCR box under the actor's transform; nullopt when it has none.
std::optional<Obb> zone_box(const model::Actor&);

namespace detail {
// Must-fail mutants of fw_volumes_tests (6.3).
enum class VolumeMutant : u8 {
    None, PlayerGravityReverted, ScratchNoShape, TwoUndos, PathGap,
    KindByShape, PathPointsLost, RecordMissing, VRowRecorded, DeadScriptUse, RecognizerUnregistered, RecognizerOneBox,
    RecognizerBodyOnly, UnknownAsFirst, OfferEventOff,
};
void         set_volume_mutant(VolumeMutant) noexcept;
VolumeMutant volume_mutant() noexcept;
void set_volume_kinds_for_test(std::vector<VolumeKind>);
}  // namespace detail

}  // namespace echo::ui::volumes

namespace echo::ui { class EditorController; struct OriginRecognizeContext; }

// app/fw_volumes_origin.cpp (FWR-36).
namespace echo::ui::origin_volumes {
// The origin recogniser FW-VOLUMES registers for `gate` ("volume:<key>"); null when it registers none.
using VolumeRecognizer = std::vector<model::FeatureOrigin> (*)(const OriginRecognizeContext&);
VolumeRecognizer volume_recognizer(std::string_view gate);
// The record a placed volume writes; placement and the recognisers build it alike.
model::FeatureOrigin volume_record(const model::Actor&, const volumes::VolumeKind&, std::string graph, u64 group, u32 index);
// The offer test hashes a zone's enter event on the open map. The editor's source names that map while `doc` is
// the noted Shell's document; with no source (fw_origin_tests) or no map the test does not run.
using OfferMapSource = std::optional<std::string> (*)(const model::Document&);
void set_offer_map_source(OfferMapSource) noexcept;
}  // namespace echo::ui::origin_volumes

namespace echo::shell {
struct Shell;
struct AddPlace;
// Template-first for Component kinds; Scripted builds the starter graph with `params` through
// gamemode::gated_starter and attaches it; Path lays one Scripted zone per segment of `points` (>= 2, world space) by the layout rule, with its
// push vector along the segment. A Scripted or Path placement always writes its origin records (2.7), and a Component
// or Route placement only when evidence::use_record_needed("volume:<key>") (rev 4, H2). Records go inside the same
// compound: ONE undo step. Selects the new object(s). Refuses VOLKIND.NOT_OFFERED (with `why`) unless offered(), and
// VOLKIND.PARAM.MISSING for a required param left out (the return zone's x, y, z).
Status place_volume_kind(Shell&, std::string_view key, const AddPlace&,
                         std::span<const model::mode::PartArg> params = {}, std::span<const Vec3> points = {});
// Interface addition (FWR-1): the 2.2 Agent contract's `half_size?`. A Scripted, Path or from-scratch Component kind is
// sized inside the same compound; VOLKIND.SIZE.BAD refuses a size not above 0, VOLKIND.SIZE.ROUTE a Route row and
// VOLKIND.SIZE.COPIED a V Component row (each is resized after it is placed, as in the GUI).
Status place_volume_kind(Shell&, std::string_view key, const AddPlace&, std::span<const model::mode::PartArg> params,
                         std::span<const Vec3> points, std::optional<Vec3> half_size);
// A click in the window: a zone that acts on an object takes the selected one if it can move, else the map's disc.
Status place_volume_here(Shell&, const ui::volumes::VolumeKind&, const AddPlace&);
// True while such a zone has nothing to act on, so a click in the map would only be refused.
bool volume_lacks_target(const Shell&, const ui::volumes::VolumeKind&);
// Interface addition (FWR-1): the volume point tool (app/volume_point_tool.cpp) for a Path kind or the return zone:
// clicks pick points, Enter places through place_volume_kind, Esc cancels.
void start_volume_points(Shell&, std::string_view kind_key, const AddPlace&);
// Interface addition (FWR-1): the agent's create {volume} reaches place_volume_kind through the Shell that owns
// its controller. The point tool notes the Shell every frame; null before the window's first frame.
void   note_volume_shell(const Shell&);
Shell* volume_shell_for(const ui::EditorController&);
// The agent library links without app/*.cpp, so create {volume} calls the two above through these hooks, which
// volume_place.cpp installs. A host without the editor leaves them unset and the create refuses E_UNAVAILABLE.
struct VolumeAgentHooks {
    Shell* (*shell_for)(const ui::EditorController&) = nullptr;
    Status (*place)(Shell&, std::string_view key, const AddPlace&, std::span<const model::mode::PartArg> params,
                    std::span<const Vec3> points, std::optional<Vec3> half_size) = nullptr;
};
void set_volume_agent_hooks(const VolumeAgentHooks&) noexcept;
// Interface addition (FWR-1): the tooltip the Volume... submenu last showed for a hovered row (the real-click selftest).
const std::string& volume_row_tooltip();
using ui::origin_volumes::VolumeRecognizer;
using ui::origin_volumes::volume_recognizer;
}  // namespace echo::shell
