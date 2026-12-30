// Combat tuning cards over the combat_layouts.cpp tables: guns, bullets, magazines, explosions, aim assist, turrets and
// damageables. "Stock" in a tooltip is measured over every stock combat file (109 damageables, 600 guns, 45 bullets,
// 35 magazines, 48 explosions, 75 aim assists, 5 turrets). Runtime slots, pads and pool sizes stay in Advanced.
#include "editor_kit.hpp"
#include "media_editors.hpp"
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/spec-registry/registry.hpp>
#include <imgui.h>
#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
namespace {

template <const std::string_view* Fields, std::size_t N>
void level_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    media::level_values(scope.document(), scope.names(), std::span<const std::string_view>(Fields, N), out);
}

#define ECHO_LEVEL_SOURCE(name, ...)                          \
    constexpr std::string_view name##_fields[] = {__VA_ARGS__}; \
    constexpr SymbolSource name = level_symbols<name##_fields, std::size(name##_fields)>;

ECHO_LEVEL_SOURCE(bullet_effects, "collisionpfx", "trailpfx", "explosionpfx", "collisionpfx_b", "trailpfx_b", "explosionpfx_b")
ECHO_LEVEL_SOURCE(weapon_classes, "type")
ECHO_LEVEL_SOURCE(damageable_types, "damageabletype")
ECHO_LEVEL_SOURCE(damage_types, "damagetype")
#undef ECHO_LEVEL_SOURCE

constexpr std::string_view kPad28[] = {"props_pad28"};

// The gun and the turret name their bullet, an actor with a bullet component, by nodeid; the gun also names its
// muzzle, an actor with a component named ncaTransform (combat_layouts.cpp; 600 of 600 stock rows).
template <bool (*Keep)(const model::ComponentInstance&)>
void actors_holding(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    for (const model::Actor& actor : scope.document().actors) {
        if (std::ranges::any_of(actor.components, Keep)) out.push_back({static_cast<u64>(actor.nodeid), actor_label(scope, actor), {}});
    }
}
bool is_bullet(const model::ComponentInstance& component) {
    static const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name("CR15NetBulletCRWin10"));
    return layout != nullptr && component.system == registry::system_key_of(*layout);
}
bool is_nca_transform(const model::ComponentInstance& component) {
    static const u64 name = static_cast<u64>(rad_hash("ncaTransform"));
    return static_cast<u64>(component.instance_name) == name;
}

// ── Guns (CR15NetGunCR)

constexpr FieldSpec kGunFields[] = {
    {.field = "type", .label = "Weapon class",
     .tooltip = "Which weapon this is. Offered: the classes this level's guns use. Stock: assault, blaster, scout, rocket, "
                "magnum, smg and more, 75 guns each.",
     .widget = Widget::Symbol, .source = weapon_classes},
    {.field = "spread", .label = "Spread", .tooltip = "How far shots stray from where the gun points. Stock: 0 on every gun.",
     .widget = Widget::Float, .min = 0.f, .max = 45.f, .speed = 0.05f, .unit = "deg"},
    {.field = "spreaddistribution", .label = "Spread falloff",
     .tooltip = "How strongly shots gather toward the centre of the spread. Stock: 1 (0.5 on one weapon class).",
     .widget = Widget::Float, .min = 0.f, .max = 20.f, .speed = 0.01f, .unit = "x"},
    {.field = "playeraccel", .label = "Recoil push", .tooltip = "Push the shooter gets from each shot. Stock: 0.5 to 10 by weapon class.",
     .widget = Widget::Float, .min = 0.f, .max = 500.f, .speed = 0.1f, .unit = "m/s/s", .group = "Recoil"},
    {.field = "playeracceltime", .label = "Recoil push time", .tooltip = "How long each shot's push lasts. Stock: 0.05 to 0.15 s.",
     .widget = Widget::Float, .min = 0.f, .max = 10.f, .speed = 0.01f, .unit = "s", .group = "Recoil"},
    {.field = "playeraccelmaxvel", .label = "Recoil top speed", .tooltip = "Fastest the recoil can push the shooter. Stock: 10 m/s on every gun.",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.05f, .unit = "m/s", .group = "Recoil"},
    {.field = "bulletinstance_nodeid", .label = "Bullet",
     .tooltip = "The bullet object this gun fires; its Bullet card sets range, damage and effects. Pick another bullet object to change what the gun shoots.",
     .widget = Widget::ActorRef, .source = actors_holding<is_bullet>},
    {.field = "attachgunonplayerjoin", .label = "Give on join", .tooltip = "Players hold this gun as soon as they join. Stock: on for every gun.",
     .widget = Widget::Bool},
    {.field = "muzzletransform_nodeid", .label = "Muzzle",
     .tooltip = "The object at the gun's muzzle, where shots start. Offered: objects with an ncaTransform component.",
     .widget = Widget::ActorRef, .source = actors_holding<is_nca_transform>, .advanced = true},
    {.field = "attachtranslation", .label = "Hand offset", .tooltip = "Where the gun sits relative to the hand.",
     .widget = Widget::Vec3, .min = -4.f, .max = 4.f, .speed = 0.001f, .unit = "m", .advanced = true},
    {.field = "attachrotation", .label = "Hand rotation", .tooltip = "How the gun is turned relative to the hand.",
     .widget = Widget::Vec3, .min = -360.f, .max = 360.f, .speed = 0.5f, .unit = "deg", .advanced = true},
};
// The owning player's slot is assigned when a player picks the gun up.
constexpr std::string_view kGunHidden[] = {"props_pad28", "ownerslot", "muzzletransform_pad", "bulletinstance_pad"};

// ── Bullets (CR15NetBulletCR)

#define ECHO_FLAG(bit, label_text, tip, is_advanced)                                                          \
    {.field = "component_flags", .label = label_text, .tooltip = tip, .widget = Widget::Bool, .group = "Behaviour", \
     .advanced = is_advanced, .flag_bit = bit}

constexpr FieldSpec kBulletFields[] = {
    {.field = "distance", .label = "Range", .tooltip = "How far a bullet flies before it is removed. Stock: 60 to 155 m (125 on most).",
     .widget = Widget::Float, .min = 0.f, .max = 4000.f, .speed = 0.5f, .unit = "m"},
    {.field = "lifetime", .label = "Lifetime", .tooltip = "How long a bullet lives before it is removed. Stock: 1 to 5 s (2 on most).",
     .widget = Widget::Float, .min = 0.f, .max = 60.f, .speed = 0.01f, .unit = "s"},
    {.field = "ricochets", .label = "Ricochets", .tooltip = "How many times a bullet bounces off surfaces. Stock: 1 on every bullet.",
     .widget = Widget::Int64, .min = 0.f, .max = 32.f, .speed = 1.f},
    {.field = "damagescalestart", .label = "Damage scale up close",
     .tooltip = "Damage multiplier at the start of the bullet's flight. Stock: 1 (20 on one bullet).",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.05f, .unit = "x", .group = "Damage"},
    {.field = "damagescaleend", .label = "Damage scale at range",
     .tooltip = "Damage multiplier at the end of the bullet's flight. Stock: 10 (60 on one bullet).",
     .widget = Widget::Float, .min = 0.f, .max = 100.f, .speed = 0.05f, .unit = "x", .group = "Damage"},
    {.field = "collisionpfx", .label = "Impact effect", .tooltip = "Effect played where a bullet hits.",
     .widget = Widget::ResourceRef, .source = bullet_effects, .group = "Effects"},
    {.field = "trailpfx", .label = "Trail effect", .tooltip = "Effect drawn behind a flying bullet.",
     .widget = Widget::ResourceRef, .source = bullet_effects, .group = "Effects"},
    {.field = "explosionpfx", .label = "Explosion effect", .tooltip = "Effect played when the bullet explodes.",
     .widget = Widget::ResourceRef, .source = bullet_effects, .group = "Effects"},
    {.field = "trailduration", .label = "Trail duration", .tooltip = "How long the trail stays visible. Stock: 0 to 0.2 s (0.1 on most).",
     .widget = Widget::Float, .min = 0.f, .max = 20.f, .speed = 0.01f, .unit = "s", .group = "Effects"},
    {.field = "decalscale", .label = "Impact mark size", .tooltip = "Size of the mark a bullet leaves on surfaces. Stock: 0.08 to 1.5 (1 on most).",
     .widget = Widget::Float, .min = 0.f, .max = 20.f, .speed = 0.01f, .unit = "x", .group = "Effects"},
    {.field = "decalfadetime", .label = "Impact mark fade time", .tooltip = "How long the mark takes to fade. Stock: 1 to 3 s.",
     .widget = Widget::Float, .min = 0.f, .max = 120.f, .speed = 0.05f, .unit = "s", .group = "Effects"},
    ECHO_FLAG(0x80, "Explodes on any hit", "The bullet explodes when it hits anything.", false),
    ECHO_FLAG(0x100, "Explodes on damageable hit", "The bullet explodes when it hits something that takes damage.", false),
    ECHO_FLAG(0x200, "Explosion scales with damage", "The explosion grows with the bullet's damage scale.", false),
    ECHO_FLAG(0x40, "Impact effect on", "Plays the impact effect where the bullet hits.", false),
    ECHO_FLAG(0x10, "Whizz-by sound", "Players near a passing bullet hear it.", true),
    ECHO_FLAG(0x20, "No whizz-by for teammates", "Teammates of the shooter don't hear the bullet pass.", true),
    ECHO_FLAG(0x400, "Trail scales with damage", "The trail grows with the bullet's damage scale.", true),
    ECHO_FLAG(0x800, "Trail length follows flight", "The trail's length is updated as the bullet flies.", true),
    ECHO_FLAG(0x1000, "Team-coloured effects", "Effects use the shooter's team colours.", true),
    ECHO_FLAG(0x2000, "Trail ends on hit", "The trail is removed when the bullet hits something.", true),
    {.field = "whizzbyradius", .label = "Whizz-by radius", .tooltip = "Players this close to a passing bullet hear it. Stock: 3 m (5 on some).",
     .widget = Widget::Float, .min = 0.f, .max = 40.f, .speed = 0.05f, .unit = "m", .advanced = true},
    {.field = "explosionoffsetscale", .label = "Explosion offset scale",
     .tooltip = "How far from the hit point the explosion is placed. Stock: 0 (1 on one bullet).", .widget = Widget::Float,
     .min = 0.f, .max = 10.f, .speed = 0.01f, .unit = "x", .advanced = true},
    {.field = "collisionpfx_b", .label = "Second impact effect", .tooltip = "Second effect played where a bullet hits.",
     .widget = Widget::ResourceRef, .source = bullet_effects, .advanced = true},
    {.field = "trailpfx_b", .label = "Second trail effect", .tooltip = "Second effect drawn behind a flying bullet.",
     .widget = Widget::ResourceRef, .source = bullet_effects, .advanced = true},
    {.field = "explosionpfx_b", .label = "Second explosion effect", .tooltip = "Second effect played when the bullet explodes.",
     .widget = Widget::ResourceRef, .source = bullet_effects, .advanced = true},
};
constexpr std::string_view kBulletHidden[] = {"props_pad28", "pad68"};

// ── Magazines (CR15NetMagazineCR)

constexpr FieldSpec kMagazineFields[] = {
    {.field = "distance", .label = "Remove beyond", .tooltip = "Spent rounds further than this are removed. Stock: 30 m on every magazine.",
     .widget = Widget::Float, .min = 0.f, .max = 4000.f, .speed = 0.5f, .unit = "m"},
    {.field = "startcullafter", .label = "Remove after", .tooltip = "Time before spent rounds start being removed. Stock: 9999 s (never).",
     .widget = Widget::Float, .min = 0.f, .max = 10000.f, .speed = 1.f, .unit = "s"},
    {.field = "component_flags", .label = "Attached to the payload", .tooltip = "The magazine rides on the payload. Stock: on for 5 of 35.",
     .widget = Widget::Bool, .flag_bit = 0x10},
};

// ── Explosions (CR15NetExplosionCR)

constexpr FieldSpec kExplosionFields[] = {
    {.field = "damagetype", .label = "Damage type",
     .tooltip = "Kind of damage dealt. Offered: the types this level's explosions use. Stock: det, scout_aoe, rocket_aoe, Arc, stun and more.",
     .widget = Widget::Symbol, .source = damage_types, .group = "Damage"},
    {.field = "neardamageradius", .label = "Full damage radius",
     .tooltip = "Inside this radius the explosion deals its full damage. Stock: 0.5 to 3 m.",
     .widget = Widget::Float, .min = 0.f, .max = 200.f, .speed = 0.05f, .unit = "m", .group = "Damage"},
    {.field = "fardamageradius", .label = "Damage radius", .tooltip = "Outside this radius the explosion deals no damage. Stock: 0 to 3 m.",
     .widget = Widget::Float, .min = 0.f, .max = 400.f, .speed = 0.05f, .unit = "m", .group = "Damage"},
    {.field = "neardamage", .label = "Damage at the centre", .tooltip = "Damage dealt inside the full damage radius. Stock: 0 to 40.",
     .widget = Widget::Float, .min = 0.f, .max = 2000.f, .speed = 0.5f, .unit = "hp", .group = "Damage"},
    {.field = "fardamage", .label = "Damage at the edge", .tooltip = "Damage dealt at the edge of the damage radius. Stock: 0 to 40.",
     .widget = Widget::Float, .min = 0.f, .max = 2000.f, .speed = 0.5f, .unit = "hp", .group = "Damage"},
    {.field = "damagefalloffexponent", .label = "Damage falloff",
     .tooltip = "Shape of the drop from centre to edge damage; 1 is linear. Stock: 1 or 1.1.",
     .widget = Widget::Float, .min = 0.f, .max = 20.f, .speed = 0.01f, .unit = "x", .group = "Damage"},
    {.field = "ownerdamagemodifier", .label = "Damage to the shooter",
     .tooltip = "Damage multiplier for the player who caused the explosion. Stock: 1 (0.5 on one).",
     .widget = Widget::Float, .min = 0.f, .max = 10.f, .speed = 0.01f, .unit = "x", .group = "Damage"},
    {.field = "nearforceradius", .label = "Full push radius",
     .tooltip = "Inside this radius the explosion pushes with its full force. Stock: 0 or 1.8 m.",
     .widget = Widget::Float, .min = 0.f, .max = 200.f, .speed = 0.05f, .unit = "m", .group = "Push"},
    {.field = "farforceradius", .label = "Push radius", .tooltip = "Outside this radius the explosion pushes nothing. Stock: 0 or 1.8 m.",
     .widget = Widget::Float, .min = 0.f, .max = 400.f, .speed = 0.05f, .unit = "m", .group = "Push"},
    {.field = "nearforceimpulse", .label = "Push at the centre", .tooltip = "Impulse given inside the full push radius. Stock: 0 or 5.",
     .widget = Widget::Float, .min = 0.f, .max = 2000.f, .speed = 0.5f, .unit = "Ns", .group = "Push"},
    {.field = "farforceimpulse", .label = "Push at the edge", .tooltip = "Impulse given at the edge of the push radius. Stock: 0 or 3.",
     .widget = Widget::Float, .min = 0.f, .max = 2000.f, .speed = 0.5f, .unit = "Ns", .group = "Push"},
    {.field = "forcefalloffexponent", .label = "Push falloff",
     .tooltip = "Shape of the drop from centre to edge push; 1 is linear. Stock: 1 (0 on one).",
     .widget = Widget::Float, .min = 0.f, .max = 20.f, .speed = 0.01f, .unit = "x", .group = "Push"},
    ECHO_FLAG(0x80, "Damages the shooter", "The player who caused the explosion can be hurt by it. Stock: on for 43 of 48.", false),
    ECHO_FLAG(0x100, "Players only", "Only players take damage; objects are left alone.", false),
    ECHO_FLAG(0x1000, "Friendly fire", "Teammates of the shooter take damage too.", false),
    ECHO_FLAG(0x200, "Heals", "Heals what it hits instead of damaging it.", false),
    ECHO_FLAG(0x10, "Stuns", "Players caught in it are stunned.", false),
    ECHO_FLAG(0x20, "Makes players drop items", "Players caught in it drop what they hold.", false),
    ECHO_FLAG(0x40, "Nearest target only", "Only the closest target is affected.", true),
    ECHO_FLAG(0x400, "Chains", "Sets off the chained explosion on what it hits.", true),
    ECHO_FLAG(0x800, "Skips targets already hit", "Targets the bullet hit directly take no explosion damage.", true),
    ECHO_FLAG(0x2000, "Ignores immunity", "Damages targets that are otherwise immune.", true),
};
constexpr std::string_view kExplosionHidden[] = {"props_pad28", "pad56"};
#undef ECHO_FLAG

// ── Aim assist and turrets (CR15NetAimAssistCR, CR15NetAutoTargetCR)

constexpr FieldSpec kAimAssistFields[] = {
    {.field = "enterangle", .label = "Lock-on angle", .tooltip = "Aim within this angle of the target to start assisting. Stock: 10 deg on all 75.",
     .widget = Widget::Float, .min = 0.f, .max = 180.f, .speed = 0.1f, .unit = "deg"},
    {.field = "entertime", .label = "Lock-on time", .tooltip = "How long the aim must stay inside the lock-on angle. Stock: 0.25 s.",
     .widget = Widget::Float, .min = 0.f, .max = 10.f, .speed = 0.01f, .unit = "s"},
    {.field = "exitangle", .label = "Release angle", .tooltip = "Aim beyond this angle to stop assisting. Stock: 20 deg on all 75.",
     .widget = Widget::Float, .min = 0.f, .max = 180.f, .speed = 0.1f, .unit = "deg"},
    {.field = "exittime", .label = "Release time", .tooltip = "How long the aim must stay outside the release angle. Stock: 0.25 s.",
     .widget = Widget::Float, .min = 0.f, .max = 10.f, .speed = 0.01f, .unit = "s"},
};

constexpr FieldSpec kAutoTargetFields[] = {
    {.field = "maxtargetdistance", .label = "Target range", .tooltip = "Farthest a target can be and still be shot at. Stock: 20 m on all 5.",
     .widget = Widget::Float, .min = 0.f, .max = 2000.f, .speed = 0.5f, .unit = "m"},
    {.field = "firerate", .label = "Time between shots", .tooltip = "Seconds from one shot to the next: a smaller number shoots faster. Stock: 0.3 s on all 5.", .widget = Widget::Float,
     .min = 0.f, .max = 60.f, .speed = 0.05f, .unit = "s"},
    {.field = "damage", .label = "Damage", .tooltip = "Damage dealt by each shot. Stock: 2 on all 5.", .widget = Widget::Float,
     .min = 0.f, .max = 2000.f, .speed = 0.5f, .unit = "hp"},
    {.field = "bulletspeed", .label = "Bullet speed", .tooltip = "The game doesn't read this number: bullets stand still until a script sets their speed. Stock: 0 on all 5.", .widget = Widget::Float,
     .min = 0.f, .max = 2000.f, .speed = 0.5f, .unit = "m/s"},
    {.field = "bulletinstance_nodeid", .label = "Bullet", .tooltip = "The bullet object this turret fires (5 of 5 stock rows name one).",
     .widget = Widget::ActorRef, .source = actors_holding<is_bullet>, .advanced = true},
    {.field = "muzzlerefpoint_position", .label = "Muzzle position", .tooltip = "Where shots leave, relative to the object.",
     .widget = Widget::Vec3, .min = -50.f, .max = 50.f, .speed = 0.005f, .unit = "m", .advanced = true},
};
constexpr std::string_view kAutoTargetHidden[] = {"props_pad28", "bulletinstance_pad"};
// FA-CR-18 asks for an arc and a target filter. SR15NetAutoTargetCD's record ends at the bullet reference (range, fire
// rate, damage, bullet speed, muzzle, bullet) and holds neither.
constexpr AbsentField kTurretAbsent[] = {
    {"Arc", "Not stored on this component: its record holds the range, fire rate, damage, bullet speed, muzzle and "
            "bullet only, so the game decides how far the turret turns."},
    {"Target filter", "Not stored on this component: its record holds the range, fire rate, damage, bullet speed, muzzle "
                      "and bullet only, so the game decides what the turret shoots at."},
};
void turret_body(EditContext&) { draw_absent_fields(kTurretAbsent); }

// ── Health and shields (CR15NetDamageableCR)

constexpr FieldSpec kDamageableFields[] = {
    {.field = "maxshield", .label = "Max shield",
     .tooltip = "Damage the shield absorbs before health is lost. Stock: 112 on the player, 0 on every other damageable.",
     .widget = Widget::Float, .min = 0.f, .max = 10000.f, .speed = 0.5f, .unit = "hp"},
    {.field = "maxhealth", .label = "Max health",
     .tooltip = "Damage taken once the shield is gone before the object is destroyed. Stock: 7 on the player; 101 to 9999 on objects.",
     .widget = Widget::Float, .min = 0.f, .max = 10000.f, .speed = 0.5f, .unit = "hp"},
    {.field = "regenstartdelaytime", .label = "Regen start delay",
     .tooltip = "Time after the last hit before regeneration starts. Stock: 11.5 s on the player; 0, or very large values "
                "for no regeneration, on objects.",
     .widget = Widget::Float, .min = 0.f, .max = 200000.f, .speed = 0.5f, .unit = "s"},
    {.field = "fullregenduration", .label = "Full regen duration",
     .tooltip = "Time to regenerate from empty to full. Stock: 1.5 s on the player.",
     .widget = Widget::Float, .min = 0.f, .max = 120.f, .speed = 0.05f, .unit = "s"},
    {.field = "damageabletype", .label = "Damage type",
     .tooltip = "What kind of target this is, which decides how weapons treat it. Offered: the types this level's damageables "
                "use. Stock: Player, barrier, Arc, det, stun.",
     .widget = Widget::Symbol, .source = damageable_types},
    {.field = "component_flags", .label = "Shows damage numbers", .tooltip = "Hits on this object show the damage dealt.",
     .widget = Widget::Bool, .flag_bit = 0x20},
    {.field = "component_flags", .label = "Takes damage after death", .tooltip = "Hits still count after its health reaches zero.",
     .widget = Widget::Bool, .flag_bit = 0x40},
    {.field = "component_flags", .label = "Lets damage through", .tooltip = "Shots that hit it carry on to what is behind.",
     .widget = Widget::Bool, .flag_bit = 0x100},
    {.field = "component_flags", .label = "Local health", .tooltip = "Health is tracked on each player's machine instead of shared.",
     .widget = Widget::Bool, .advanced = true, .flag_bit = 0x10},
    {.field = "component_flags", .label = "Human body parts", .tooltip = "Damage depends on the body part that is hit.",
     .widget = Widget::Bool, .advanced = true, .flag_bit = 0x80},
    {.field = "component_flags", .label = "Exhaustive volume check", .tooltip = "Tests every volume of the object for hits (slower).",
     .widget = Widget::Bool, .advanced = true, .flag_bit = 0x200},
};
void damageable_body(EditContext&) {
    ::echo::shell::kit::TextDisabled("Stock player (28 of 28 rows of type Player): shield 112, health 7, regen after 11.5 s, full in 1.5 s.");
}

void summary_AutoTargetFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kAutoTargetFields, 2, buf, cap); }
void summary_BulletFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kBulletFields, 2, buf, cap); }
void summary_DamageableFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kDamageableFields, 2, buf, cap); }
void summary_ExplosionFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kExplosionFields, 2, buf, cap); }
void summary_GunFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kGunFields, 2, buf, cap); }

const ComponentEditor kEditors[] = {
    {.type_name = "CR15NetGunCR", .title = "Gun", .fields = kGunFields, .hidden = kGunHidden, .order = 67, .summary = summary_GunFields},
    {.type_name = "CR15NetBulletCR", .title = "Bullet", .fields = kBulletFields, .hidden = kBulletHidden, .order = 68, .summary = summary_BulletFields},
    {.type_name = "CR15NetMagazineCR", .title = "Magazine", .fields = kMagazineFields, .hidden = kPad28, .order = 69},
    {.type_name = "CR15NetExplosionCR", .title = "Explosion", .fields = kExplosionFields, .hidden = kExplosionHidden, .order = 70, .summary = summary_ExplosionFields},
    {.type_name = "CR15NetAimAssistCR", .title = "Aim assist", .fields = kAimAssistFields, .hidden = kPad28, .order = 71},
    {.type_name = "CR15NetAutoTargetCR", .title = "Turret", .fields = kAutoTargetFields, .hidden = kAutoTargetHidden, .draw = turret_body,
     .order = 72, .summary = summary_AutoTargetFields},
    {.type_name = "CR15NetDamageableCR", .title = "Health and shield", .fields = kDamageableFields, .hidden = kPad28,
     .draw = damageable_body, .order = 73, .summary = summary_DamageableFields},
};

template <std::size_t... I>
auto register_all(std::index_sequence<I...>) {
    return std::array<ComponentEditorRegistration, sizeof...(I)>{ComponentEditorRegistration{kEditors[I]}...};
}
const auto kRegistrations = register_all(std::make_index_sequence<std::size(kEditors)>{});

}  // namespace

}  // namespace echo::ui::inspect
