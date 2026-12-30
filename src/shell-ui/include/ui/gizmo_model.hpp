#pragma once
// UI_GIZMOS §3.3 (G0, frozen), §5.1-§5.2, §5.7, §7: what each marker actor, light and ownerless shape group
// shows as a gizmo. Derived from the Document; no ImGui.
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/codecs/scene_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::render {
struct SceneData;
}

namespace echo::ui {

struct CanvasRowSet;   // U0: canvas_rows.hpp

enum class GizmoCategory : u8 { Gameplay, Lights, Ui, Volumes, Cameras, Effects, Sound, Decals, Logic, Navigation, Helpers, Other, Count };
inline constexpr std::size_t kGizmoCategoryCount = static_cast<std::size_t>(GizmoCategory::Count);
enum class GizmoTier : u8 { Primary, Secondary };          // §5.3: Secondary = smaller, dimmer
enum class GizmoKind : u8 {
    SpawnPoint, Goal, Disc, GrabPoint, TeamObject, Platform, KillVolume, CaptureVolume, VolumeQuery, Checkpoint,
    PointLight, SpotLight, DirectionalLight, SunLight,
    SpectatorCamera,                                            // Rev 2: outranks the UI kinds
    Canvas, SharedCanvas, UiPage, Button, Billboard,
    Effect, Decal, Sound, AmbientSound,
    Script, Event, List, Input, Variable,
    Waypoint, Navigation,
    LevelBounds, Lod, LodZone, Culling, Streaming, Config, BareTransform,
    ShapeGroup, Other, Count };
inline constexpr std::size_t kGizmoKindCount = static_cast<std::size_t>(GizmoKind::Count);
struct GizmoRef {                       // what a click selects
    enum class Type : u8 { Actor, Light, ShapeGroup } type{Type::Actor};   // Light/ShapeGroup: OWNERLESS only (F5)
    u32 value{};                        // Actor: ActorId value; Light: row index; ShapeGroup: index into shape_groups()
    u64 key{};                          // Actor: nodeid; Light: SceneLight::id; ShapeGroup: map1 key
    friend bool operator==(const GizmoRef&, const GizmoRef&) = default;
};
enum GizmoPip : u8 { kPipNone = 0, kPipHud = 1u << 0, kPipWarning = 1u << 1, kPipLights = 1u << 2 };
struct GizmoItem {
    GizmoRef      ref;                  // an owned light's item refs its OWNER actor
    GizmoKind     kind{GizmoKind::Other};
    GizmoCategory category{GizmoCategory::Other};
    GizmoTier     tier{GizmoTier::Primary};
    u16           priority{};           // §5.5; owner-placed items get +0x8000
    u32           tint{};               // 0xAABBGGRR display colour
    Vec3          position{};           // world, metres
    Vec3          forward{};
    u32           placement{kNone};     // SceneData instance index of the actor's marker, for live drag positions
    u32           light{kNone};         // index into lights() when this item draws a light
    u32           component{kNone};     // a part icon: the actor's component row it stands for (an effect on a mesh actor)
    u8            pips{kPipNone};
    u8            pip_count{};          // HUD canvases on the actor, or lights on the owner
    bool          owner_placed{};       // §5.7: never faded out, never absorbed by a stock anchor, never category-hidden
    static constexpr u32 kNone = 0xFFFFFFFFu;
};
struct GizmoLight  { u32 row; u64 id; codecs::SceneLight row_data;
                     std::optional<ActorId> owner;          // F5: first live candidate of light_owners[row]
                     u8 owner_candidates; };                 // 0 = ownerless; > 1 = multi-owner (positions must agree)
struct GizmoShape  { u32 index; u64 group_key; u8 array; std::vector<u8> geometry; std::optional<ActorId> owner; };
struct GizmoShapeGroup { u64 key; std::vector<u32> shapes; Vec3 centre; std::optional<ActorId> owner; };
struct GizmoInputs {
    const model::Document*                doc{};
    const render::SceneData*              scene{};
    const CanvasRowSet*                   canvases{};      // U0
    const std::unordered_set<u64>*        stock_nodeids{}; // nodeids of the stock level the document was opened from;
                                                           // empty set = from-scratch map (every actor is the owner's);
                                                           // nullptr = source unknown → only `touched` marks owner-placed
    const std::unordered_set<u32>*        touched{};       // ActorId values created or edited by commands this session
};
class GizmoModel {
public:
    void rebuild(const GizmoInputs&);
    // Once per drop: takes the moved actors' items, lights and shapes to where rebuild() would put them. The Document's
    // actors, lights and components are otherwise those of the last rebuild. False: the shapes no longer match it, so rebuild.
    bool follow_moved(const model::Document&, std::span<const ActorId> moved);
    std::span<const GizmoItem>        items() const noexcept;
    std::span<const GizmoLight>       lights() const noexcept;
    std::span<const GizmoShape>       shapes() const noexcept;
    std::span<const GizmoShapeGroup>  shape_groups() const noexcept;
    std::span<const u32>              lights_of(ActorId) const noexcept;   // F5: the owner's light rows
    u32  count(GizmoCategory) const noexcept;
    std::string label(const GizmoItem&) const;
    std::string value(const GizmoItem&) const;
    const std::vector<Diagnostic>& diagnostics() const& noexcept;
    std::vector<Diagnostic>        diagnostics() const&& { return diagnostics(); }
    u64 revision() const noexcept;
    using ValueProvider = std::function<std::string(const GizmoItem&)>;
    void set_value_provider(GizmoKind, ValueProvider);

private:
    struct ActorSlot { u32 actor_index; u32 item; };   // item: its own item, or kNone when a light stands for it

    std::size_t index_of(const GizmoItem&) const noexcept;
    std::optional<Vec3> centre_of(const GizmoShapeGroup&) const noexcept;

    std::vector<GizmoItem>                    items_;
    std::vector<std::string>                  labels_;         // parallel to items_
    std::vector<std::string>                  values_;         // parallel to items_
    std::vector<GizmoLight>                   lights_;
    std::vector<u32>                          light_item_;     // per light: its item
    std::vector<std::optional<u32>>           light_owner_;    // per light: its owner's index in Document::actors
    std::vector<GizmoShape>                   shapes_;
    std::vector<GizmoShapeGroup>              shape_groups_;
    std::unordered_map<u32, ActorSlot>        actor_slot_;     // ActorId value -> slot, for marker actors and light owners
    std::unordered_map<u32, std::vector<u32>> lights_of_;      // owner ActorId value -> indices into lights_
    std::unordered_map<u32, std::vector<u32>> parts_of_;       // ActorId value -> its part icon items
    std::array<u32, kGizmoCategoryCount>      counts_{};
    std::array<ValueProvider, kGizmoKindCount> providers_;
    std::vector<Diagnostic>                   diagnostics_;
    u64                                       revision_{};
};

// One row of the type-name stem table, in precedence order. `prefix`: any type name starting with the stem
// matches (CR15UIPage*); otherwise the name must continue with "CR" after the stem (CTag never matches CTagged).
struct GizmoKindStem { std::string_view stem; GizmoKind kind; bool prefix; };
std::span<const GizmoKindStem> gizmo_kind_stems() noexcept;
// The resolved type name of a system (cr_emitter_for_system, cr_layout_for_system, component_space_key);
// empty when none of them knows it.
std::string_view gizmo_type_name(CsNameHash) noexcept;

GizmoKind     gizmo_kind_of(std::span<const CsNameHash> systems) noexcept;   // type-name stems only
std::vector<GizmoKind> gizmo_kinds_of(const model::Document&);               // the same for every object, in their order
// The same against another stem table: tests drive it with an empty one.
GizmoKind     gizmo_kind_of(std::span<const CsNameHash> systems, std::span<const GizmoKindStem> stems) noexcept;
GizmoCategory gizmo_category_of(GizmoKind) noexcept;
GizmoTier     gizmo_tier_of(GizmoCategory) noexcept;

// A line row (SShapeLists array 1): rotation at +0, start at +16, length at +28. The line runs along the
// rotated +Z ([I], from the stock rows; see GIZMO_G5 report).
struct GizmoLine { Vec3 start, end; };
std::optional<GizmoLine> gizmo_line(std::span<const u8> geometry) noexcept;
// Where a point, line, sphere or box sits: the point, the line's midpoint, the sphere's or box's centre.
std::optional<Vec3> gizmo_shape_anchor(u8 shapelists_array, std::span<const u8> geometry) noexcept;
}  // namespace echo::ui
