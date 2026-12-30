// B9 (census tail): cards for the remaining Friendly/Auto component types with values a mapper would change:
// model tint and detail distance, animation clips, actor detail distances, moving platforms, follow-player
// distances and physics responses (combat tuning is combat_editors.cpp). Runtime slots, pool sizes and actor
// links stay in Advanced.
#include "editor_kit.hpp"
#include "interact_editors.hpp"
#include "media_editors.hpp"
#include "team_items.hpp"
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/light_groups.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/spec-registry/registry.hpp>
#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::ui::inspect {

void static_model_body(EditContext& edit);   // core_editors.cpp
namespace {

template <const std::string_view* Fields, std::size_t N>
void level_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    media::level_values(scope.document(), scope.names(), std::span<const std::string_view>(Fields, N), out);
}

#define ECHO_LEVEL_SOURCE(name, ...)                          \
    constexpr std::string_view name##_fields[] = {__VA_ARGS__}; \
    constexpr SymbolSource name = level_symbols<name##_fields, std::size(name##_fields)>;

ECHO_LEVEL_SOURCE(model_assets, "asset")
ECHO_LEVEL_SOURCE(model_transforms, "transformname")
ECHO_LEVEL_SOURCE(anim_clips, "init.BaseAnimId.name", "init.SetupAnimId.name")
ECHO_LEVEL_SOURCE(anim_sets, "init.BaseAnimId.animset", "init.SetupAnimId.animset")
ECHO_LEVEL_SOURCE(anim_nodes, "init.defaultnode")
ECHO_LEVEL_SOURCE(anim_layers, "init.baseanimlayer")
ECHO_LEVEL_SOURCE(trail_materials, "material")
ECHO_LEVEL_SOURCE(trail_attachments, "attachment")
#undef ECHO_LEVEL_SOURCE

constexpr std::string_view kPad28[] = {"props_pad28"};

// ── Static and instanced models (CStaticInstanceModelCR, CInstanceModelCR)

#define ECHO_MODEL_ASSET                                                                                                     \
    {.field = "asset", .label = "Model", .tooltip = "Model this component draws.", .widget = Widget::ResourceRef,           \
     .read_only = true, .source = model_assets,                                                                            \
     .disabled_reason = "An instanced model draws one model for a whole group of instances through the level's instance tables, and the editor can't rebuild those tables for another model. To use another model, place it from the Library and delete this one."}

#define ECHO_MODEL_FIELDS                                                                                                    \
    {.field = "r", .label = "Tint", .tooltip = "Colour multiplied into the model's own colours; white leaves them as is.",  \
     .widget = Widget::ColourRgba, .channel_fields = {"g", "b", "a"}},                                                      \
    {.field = "loddistancescale", .label = "Detail distance scale",                                                         \
     .tooltip = "Scales the distances at which the model switches to lower detail; above 1 keeps detail further away.",    \
     .widget = Widget::Float, .min = 0.f, .max = 20.f, .speed = 0.01f, .unit = "x"},                                       \
    {.field = "transformname", .label = "Drawn at", .tooltip = "The named point the model is drawn at.",            \
     .widget = Widget::Symbol, .source = model_transforms, .advanced = true},                                              \
    {.field = "LightMaskBitFlags", .label = "Light groups", .tooltip = "Which light groups light this model.",           \
     .widget = Widget::Flags, .items = ui::kLightGroupItems},                                                              \
    {.field = "LightMaskBitFlags", .label = "Light group bits", .tooltip = "The light groups as a 16-bit mask.",          \
     .widget = Widget::Int, .min = 0.f, .max = 65535.f, .speed = 1.f, .advanced = true},                                   \
    {.field = "lodmask", .label = "Detail levels used", .tooltip = "Which detail levels of the model are drawn (bit mask).",\
     .widget = Widget::Int, .min = 0.f, .max = 65535.f, .speed = 1.f, .advanced = true}

// The static asset row is hidden: static_model_body swaps it through author_swap_static_model.
constexpr FieldSpec kStaticModelFields[] = {ECHO_MODEL_FIELDS};
constexpr FieldSpec kInstanceModelFields[] = {ECHO_MODEL_ASSET, ECHO_MODEL_FIELDS};
#undef ECHO_MODEL_FIELDS
#undef ECHO_MODEL_ASSET
// Written by the bake: the merged-model parent and the indices into the level's model tables.
constexpr std::string_view kStaticModelHidden[] = {"asset", "hlodparent.actor", "hlodparent.name", "assetindex", "hlodparentindex"};
constexpr std::string_view kInstanceModelHidden[] = {"instanceindices.value"};

// ── Animation (CAnimationCR, CCharacterAnimationCR)

#define ECHO_ANIMATION_FIELDS                                                                                                \
    {.field = "init.BaseAnimId.name", .label = "Animation", .tooltip = "Animation the model plays from the start.",        \
     .widget = Widget::Symbol, .source = anim_clips},                                                                      \
    {.field = "init.BaseAnimId.animset", .label = "Animation set", .tooltip = "Animation set the animation is taken from.", \
     .widget = Widget::Symbol, .source = anim_sets},                                                                       \
    {.field = "runtime.useanimdelta", .label = "Move with the animation",                                                   \
     .tooltip = "The object follows the motion the animation carries instead of staying in place.", .widget = Widget::Bool}, \
    {.field = "init.SetupAnimId.name", .label = "Setup animation",                                                          \
     .tooltip = "Animation that poses the model once before the main animation starts.", .widget = Widget::Symbol,         \
     .source = anim_clips, .advanced = true},                                                                               \
    {.field = "init.SetupAnimId.animset", .label = "Setup animation set",                                                   \
     .tooltip = "Animation set the setup animation is taken from.", .widget = Widget::Symbol, .source = anim_sets,         \
     .advanced = true},                                                                                                     \
    {.field = "init.maxblenders", .label = "Blend slots", .tooltip = "How many animations can blend at once.",             \
     .widget = Widget::Int, .min = 0.f, .max = 256.f, .speed = 1.f, .advanced = true},                                     \
    {.field = "init.maxcallbacks", .label = "Callback slots", .tooltip = "How many animation callbacks can be pending.",   \
     .widget = Widget::Int, .min = 0.f, .max = 256.f, .speed = 1.f, .advanced = true},                                     \
    {.field = "init.maxanimtriggers", .label = "Trigger slots", .tooltip = "How many animation triggers can be pending.",  \
     .widget = Widget::Int, .min = 0.f, .max = 256.f, .speed = 1.f, .advanced = true},                                     \
    {.field = "init.maxrealanimators", .label = "Animator slots", .tooltip = "How many animators can run at once.",        \
     .widget = Widget::Int, .min = 0.f, .max = 256.f, .speed = 1.f, .advanced = true}

constexpr FieldSpec kAnimationFields[] = {ECHO_ANIMATION_FIELDS};
constexpr FieldSpec kCharacterAnimationFields[] = {
    ECHO_ANIMATION_FIELDS,
    {.field = "init.defaultnode", .label = "Start node",
     .tooltip = "Node of the animation graph the character starts in (engine name: defaultnode).", .widget = Widget::Symbol,
     .source = anim_nodes, .advanced = true},
    {.field = "init.baseanimlayer", .label = "Base layer",
     .tooltip = "Animation layer the main animation plays on (engine name: baseanimlayer).", .widget = Widget::Symbol,
     .source = anim_layers, .advanced = true},
    {.field = "validateanimsexist", .label = "Check animations exist",
     .tooltip = "The engine reports animations this component names that are missing.", .widget = Widget::Bool,
     .advanced = true},
};
#undef ECHO_ANIMATION_FIELDS
constexpr std::string_view kAnimationHidden[] = {"runtime.pad4"};
constexpr std::string_view kCharacterAnimationHidden[] = {"runtime.runtime_pad4", "initanimscheme.tail384", "charanim_pad396"};

// ── Actor detail distances (CActorLODCR)

constexpr FieldSpec kActorLodFields[] = {
    {.field = "customlowdist", .label = "Near detail distance",
     .tooltip = "Within this distance the object runs at full detail.", .widget = Widget::Float, .min = 0.f,
     .max = 4000.f, .speed = 0.5f, .unit = "m"},
    {.field = "customhighdist", .label = "Far detail distance",
     .tooltip = "Beyond this distance the object runs at its lowest detail.", .widget = Widget::Float, .min = 0.f,
     .max = 4000.f, .speed = 0.5f, .unit = "m"},
    {.field = "lowrange", .label = "Near range preset", .tooltip = "Engine preset for the near distance (raw value).",
     .widget = Widget::Int, .advanced = true},
    {.field = "highrange", .label = "Far range preset", .tooltip = "Engine preset for the far distance (raw value).",
     .widget = Widget::Int, .advanced = true},
};

// ── Moving platforms (CPlatformCR, CR15PlatformCR)

#define ECHO_PLATFORM_FIELDS(speed_field)                                                                                    \
    {.field = speed_field, .label = "Speed", .tooltip = "How fast the platform travels along its path.",                   \
     .widget = Widget::Float, .min = 0.f, .max = 200.f, .speed = 0.05f, .unit = "m/s"},                                    \
    {.field = "update.beginpoint", .label = "Path start (world)",                                                        \
     .tooltip = "Where the row puts the object when it runs, in world space: the object's own place for a part that starts where it stands.", \
     .widget = Widget::Vec3, .speed = 0.01f, .unit = "m"},                                                                  \
    {.field = "update.endpoint", .label = "Path end (world)", .tooltip = "Where the row takes the object, in world space.", \
     .widget = Widget::Vec3, .speed = 0.01f, .unit = "m"},                                                                  \
    {.field = "init.initialpercent", .label = "Start point", .tooltip = "Where on its path the platform starts: 0 is the start, 1 the end.", \
     .widget = Widget::Slider, .min = 0.f, .max = 1.f},                                                                    \
    {.field = "init.init_flags", .label = "Apply start point", .tooltip = "Move the platform to its start point when the level loads.", \
     .widget = Widget::Bool, .flag_bit = 0x1},                                                                              \
    {.field = "update.delaystart", .label = "Start delay", .tooltip = "Wait before the platform starts moving.",           \
     .widget = Widget::Float, .min = 0.f, .max = 120.f, .speed = 0.05f, .unit = "s"},                                      \
    {.field = "update.disableonend", .label = "Stop at the end", .tooltip = "The platform stops when it reaches the end of its path.", \
     .widget = Widget::Bool},                                                                                               \
    interact::event_spec("update.onendevent", "End event", "Sent when the platform reaches the end of its path."),        \
    {.field = "update.rotationx", .label = "Spin around X", .tooltip = "Turning speed around the X axis (not used with Follow output).", \
     .widget = Widget::Float, .min = -720.f, .max = 720.f, .speed = 0.5f, .unit = "deg/s", .advanced = true},              \
    {.field = "update.rotationy", .label = "Spin around Y", .tooltip = "Turning speed around the Y axis (not used with Follow output).", \
     .widget = Widget::Float, .min = -720.f, .max = 720.f, .speed = 0.5f, .unit = "deg/s", .advanced = true},              \
    {.field = "update.rotationz", .label = "Spin around Z", .tooltip = "Turning speed around the Z axis (not used with Follow output).", \
     .widget = Widget::Float, .min = -720.f, .max = 720.f, .speed = 0.5f, .unit = "deg/s", .advanced = true},              \
    {.field = "update.maxrotation", .label = "Turn at full output", \
     .tooltip = "With Follow output on: the turn on each axis when the output reaches 1, in proportion below that.", \
     .widget = Widget::Vec3, .min = -360.f, .max = 360.f, .speed = 0.5f, .unit = "deg", .advanced = true, .radians = true}, \
    {.field = "update.useoutput", .label = "Follow output", \
     .tooltip = "The platform's place on its path (0 start, 1 end) and its turn follow its output value, not its own motion.", \
     .widget = Widget::Bool, .advanced = true}

constexpr FieldSpec kPlatformFields[] = {
    ECHO_PLATFORM_FIELDS("init.speed"),
    {.field = "update.cyclemode", .label = "Loop mode", .tooltip = "What the platform does at the end of its path: 0 goes back and forth, 1 starts again from the beginning, 2 stops.",
     .widget = Widget::Int, .advanced = true},
    {.field = "update.pathtype", .label = "Path type", .tooltip = "How the platform follows its path (raw value).",
     .widget = Widget::Int, .advanced = true},
};
constexpr FieldSpec kR15PlatformFields[] = {ECHO_PLATFORM_FIELDS("update.speed")};
#undef ECHO_PLATFORM_FIELDS
// The spline header words are derived from the control points.
constexpr std::string_view kPlatformHidden[] = {"init.spline.degree", "init.spline.form", "init.outputactor.pad12"};

constexpr FieldSpec kFollowPlayerFields[] = {
    {.field = "mindist", .label = "Closest distance", .tooltip = "The object stays at least this far from the player.",
     .widget = Widget::Float, .min = 0.f, .max = 200.f, .speed = 0.05f, .unit = "m"},
    {.field = "maxdist", .label = "Farthest distance", .tooltip = "The object moves to stay within this distance of the player.",
     .widget = Widget::Float, .min = 0.f, .max = 400.f, .speed = 0.05f, .unit = "m"},
};

constexpr std::string_view kFlagHidden[] = {"pad34", "pad36", "homebaseactor.pad12"};
constexpr FieldSpec kFlagFields[] = {
    {.field = "teamid", .label = "Team", .tooltip = "The team this flag belongs to. Every stock disc has no team.",
     .widget = Widget::Enum, .items = kTeamItems},
};

// ── Physics responses

constexpr FieldSpec kBounceFields[] = {
    {.field = "parallelrestitution", .label = "Bounce along the surface", .tooltip = "Share of speed along the surface kept after a bounce.",
     .widget = Widget::Slider, .min = 0.f, .max = 2.f},
    {.field = "perpendicularrestitution", .label = "Bounce off the surface", .tooltip = "Share of speed into the surface returned after a bounce.",
     .widget = Widget::Slider, .min = 0.f, .max = 2.f},
    {.field = "perpendicularrestitutionbegin", .label = "Bounce off, slow impacts",
     .tooltip = "Bounce off the surface used for the slowest impacts.", .widget = Widget::Slider, .min = 0.f,
     .max = 2.f, .advanced = true},
    {.field = "perpendicularrestitutionend", .label = "Bounce off, fast impacts",
     .tooltip = "Bounce off the surface used for the fastest impacts.", .widget = Widget::Slider, .min = 0.f,
     .max = 2.f, .advanced = true},
};

constexpr FieldSpec kDampenerFields[] = {
    {.field = "lineardecel", .label = "Slow-down", .tooltip = "How quickly the object loses speed.",
     .widget = Widget::Float, .min = 0.f, .max = 10000.f, .speed = 0.5f, .unit = "1/s"},
    {.field = "angulardecel", .label = "Spin slow-down", .tooltip = "How quickly the object stops spinning.",
     .widget = Widget::Float, .min = 0.f, .max = 10000.f, .speed = 0.5f, .unit = "1/s"},
    {.field = "conditionaldampeningoffscreentime", .label = "Off-screen time",
     .tooltip = "Time out of view after which the stronger slow-down applies.", .widget = Widget::Float, .min = 0.f,
     .max = 120.f, .speed = 0.05f, .unit = "s", .group = "When unseen or far away"},
    {.field = "conditionaldampeningdistance", .label = "Far distance",
     .tooltip = "Distance beyond which the stronger slow-down applies.", .widget = Widget::Float, .min = 0.f,
     .max = 2000.f, .speed = 0.5f, .unit = "m", .group = "When unseen or far away"},
    {.field = "conditionallineardecel", .label = "Slow-down", .tooltip = "Slow-down applied when unseen or far away.",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.01f, .unit = "1/s", .group = "When unseen or far away"},
    {.field = "conditionalangulardecel", .label = "Spin slow-down", .tooltip = "Spin slow-down applied when unseen or far away.",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.01f, .unit = "1/s", .group = "When unseen or far away"},
    {.field = "pooledlineardecel", .label = "Pooled slow-down", .tooltip = "Slow-down while the object waits in its pool.",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.01f, .unit = "1/s", .advanced = true},
    {.field = "pooledangulardecel", .label = "Pooled spin slow-down", .tooltip = "Spin slow-down while the object waits in its pool.",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.01f, .unit = "1/s", .advanced = true},
};

constexpr FieldSpec kCollisionFields[] = {
    {.field = "impactspeed", .label = "Impact speed", .tooltip = "Hits faster than this send the impact event.",
     .widget = Widget::Float, .min = 0.f, .max = 200.f, .speed = 0.05f, .unit = "m/s"},
    interact::event_spec("impactevent", "Impact event", "Sent when the object hits something faster than the impact speed."),
    interact::event_spec("strainevent", "Strain event", "Sent while the object is pushed against something."),
};
constexpr std::string_view kCollisionHidden[] = {"props_pad28", "pad52"};
// FA-CR-22 asks for friction and restitution. SR15CollisionCD's record holds the impact speed and the two events only;
// bounce is CR15BounceCR's.
constexpr AbsentField kCollisionAbsent[] = {
    {"Friction", "Not stored on this component: its record holds the impact speed and the impact and strain events only, "
                 "so the game decides friction."},
    {"Restitution", "Not stored on this component. How much an object bounces is set on its Bounce component (Bounce "
                    "along the surface, Bounce off the surface).",
     "on the Bounce component"},
};
void collision_body(EditContext&) { draw_absent_fields(kCollisionAbsent); }

constexpr FieldSpec kFrisbeeTrailFields[] = {
    {.field = "material", .label = "Trail material", .tooltip = "Material the disc's trail is drawn with.",
     .widget = Widget::ResourceRef, .source = trail_materials},
    {.field = "attachment", .label = "Attach to", .tooltip = "Named transform the trail starts from.",
     .widget = Widget::Symbol, .source = trail_attachments},
};

void summary_ActorLodFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kActorLodFields, 2, buf, cap); }
void summary_AnimationFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kAnimationFields, 2, buf, cap); }
void summary_BounceFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kBounceFields, 2, buf, cap); }
void summary_PlatformFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kPlatformFields, 2, buf, cap); }
void summary_R15PlatformFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kR15PlatformFields, 2, buf, cap); }

const ComponentEditor kEditors[] = {
    {.type_name = "CStaticInstanceModelCR", .title = "Static model", .fields = kStaticModelFields, .hidden = kStaticModelHidden, .draw = static_model_body, .order = 60},
    {.type_name = "CInstanceModelCR", .title = "Instanced model", .fields = kInstanceModelFields, .hidden = kInstanceModelHidden, .order = 61},
    {.type_name = "CAnimationCR", .title = "Animation", .fields = kAnimationFields, .hidden = kAnimationHidden, .order = 62, .summary = summary_AnimationFields},
    {.type_name = "CCharacterAnimationCR", .title = "Character animation", .fields = kCharacterAnimationFields,
     .hidden = kCharacterAnimationHidden, .order = 63},
    {.type_name = "CActorLODCR", .title = "Object detail distances", .fields = kActorLodFields, .hidden = kPad28, .order = 64, .summary = summary_ActorLodFields},
    {.type_name = "CPlatformCR", .title = "Moving platform", .fields = kPlatformFields, .hidden = kPlatformHidden, .order = 65, .summary = summary_PlatformFields},
    {.type_name = "CR15PlatformCR", .title = "Moving platform (networked)", .fields = kR15PlatformFields, .hidden = kPlatformHidden, .order = 66, .summary = summary_R15PlatformFields},
    {.type_name = "CR15NetFollowPlayerCR", .title = "Follow player", .fields = kFollowPlayerFields, .hidden = kPad28, .order = 74},
    {.type_name = "CR15FlagCR", .title = "Flag", .fields = kFlagFields, .hidden = kFlagHidden, .order = 75},
    {.type_name = "CR15BounceCR", .title = "Bounce", .fields = kBounceFields, .hidden = kPad28, .order = 76, .summary = summary_BounceFields},
    {.type_name = "CR15DampenerCR", .title = "Dampener", .fields = kDampenerFields, .hidden = kPad28, .order = 77},
    {.type_name = "CR15CollisionCR", .title = "Collision response", .fields = kCollisionFields, .hidden = kCollisionHidden,
     .draw = collision_body, .order = 78},
    {.type_name = "CR15NetFrisbeeTrailCR", .title = "Disc trail", .fields = kFrisbeeTrailFields, .order = 79},
};

template <std::size_t... I>
auto register_all(std::index_sequence<I...>) {
    return std::array<ComponentEditorRegistration, sizeof...(I)>{ComponentEditorRegistration{kEditors[I]}...};
}
const auto kRegistrations = register_all(std::make_index_sequence<std::size(kEditors)>{});

}  // namespace

}  // namespace echo::ui::inspect
