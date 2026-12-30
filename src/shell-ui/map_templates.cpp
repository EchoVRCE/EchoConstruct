#include <ui/map_templates.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/game_rules.hpp>
#include <echo/foundation/hex_key.hpp>
#include <ostream>
#include <ui/finding_text.hpp>
#include <echo/document-model/kit.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <echo/bakes/probe_set.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/kit_place.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/codecs/platform_types.hpp>
#include <echo/codecs/cr_ownership.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/inherited.hpp>
#include <echo/persistence/kit_closure.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/distribution/stock_index.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/level_layers.hpp>
#include <ui/light_defaults.hpp>
#include <ui/map_builder.hpp>
#include <ui/payload_track.hpp>
#include <ui/views.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
using model::gameplay::Mode;
using model::gameplay::SpawnKind;
using model::gameplay::Team;

namespace {

// A blank map bakes on its template's settings over the '*' law, never on a fit to the source level's stock
// lightmap (the map keeps none of that geometry). Each template carries the sky and class settings its own
// source level bakes with, so its room and volumes light as that level's do:
// - arena: mpl_arena_a's fitted row (data/derived_lighting/11941d7b...-m5-3afa3eef09f20a6d.lighting).
// - combat: mpl_combat_dyson's fitted row (data/derived_lighting/01e2142a...-m5-3afa3eef09f20a6d.lighting),
//   its sun bounce and outside_sky_range 16 included: dyson's volume reaches outside the closed room.
// - social: mpl_lobby_b2 has no fitted row (its stock lightmap's texture format 95 is refused by the fit's
//   gather), so it bakes on the '*' law; these are that row's values, ground ratio and sky range at defaults.
// dirocc_occluders=AllGeometry is the templates' own choice, so an imported wall shadows the floor in DirOcc.
constexpr std::string_view kArenaLighting = "ambient=ShortRangeSky;sun_angular_radius_deg=0.5;ambient_radiance=0.0321636,0.0391967,0.0241228;dirocc_occluders=AllGeometry;ground_ratio=0.939873,0.915501,0.896128;outside_sky_range=-1";
constexpr std::string_view kCombatLighting = "directional=RuntimeDirOcc,bounce;ambient=ShortRangeSky;sun_angular_radius_deg=0.5;ambient_radiance=0.172577,0.163537,0.163408;dirocc_occluders=AllGeometry;ground_ratio=4.19433,4.14315,4.15032;outside_sky_range=16";
constexpr std::string_view kSocialLighting = "ambient=ShortRangeSky;sun_angular_radius_deg=0.5;ambient_radiance=0.01653,0.01743,0.01087;dirocc_occluders=AllGeometry;ground_ratio=1,1,1;outside_sky_range=0";

constexpr std::array<std::string_view, 2> kArenaKits{"arena_match", "arena_tubes"};
// The mesh round each goal, which the kit's goal (only its see-through face) does not draw: the ring
// (3.3 m radius, at the goal) and the backing dish behind it (6.35 m, 3.2 m back), blue then orange.
// Each owns its stock collision, so the disc and players meet them as in the game's arena.
constexpr std::array<u64, 4> kArenaGoalSurround{0xA83E641559B631C5, 0x18A696C0E8BBFA14, 0x3497647109748F9C, 0xF7D8859DF96ADC4F};
constexpr std::array<std::string_view, 3> kCombatKits{"combat_weapons", "combat_match", "combat_chassis_zones"};
constexpr std::array<std::string_view, 4> kCapturePointKits{"combat_weapons", "combat_match", "combat_chassis_zones",
                                                            "combat_capture_point"};
constexpr std::array<std::string_view, 4> kPayloadKits{"combat_weapons", "combat_match", "combat_chassis_zones", "combat_payload"};
// mpl_combat_dyson's six spawn orb destinations (the L0 of each orb's actordata), which a player lands on.
constexpr std::array<u64, 6> kCombatEntries{0x5427D831084A4FBF, 0x2BC54B1650F0AF0D, 0x928CC627614C79A9,
                                            0xA4A149E007EA32B9, 0xFF87A5AEE2150DE3, 0x6738F0F29B102BBF};
// The spawn orb script ("spawn orb and spawn access"), whose actordata names the orb's locators.
constexpr u64 kSpawnOrbScript = 0xE57332952E1CD478;
// The disc arena_match brings, and the second one mpl_arena_a parks below its floor: a starting map has only the first.
constexpr u64 kArenaDisc = 0x91A4A5864D973E76, kArenaParkedDisc = 0x1DF6455A4E706D30;
constexpr f32 kEntryWallMargin = 3.f;
constexpr f32 kEntryLift = 0.5f;   // a short drop onto the floor rather than a spawn inside it
constexpr std::array<std::string_view, 1> kSocialKits{"social_spawns"};
constexpr std::array<std::string_view, 1> kTrueBlankArenaKits{"arena_match"};
constexpr std::array<std::string_view, 2> kTrueBlankCombatKits{"combat_weapons", "combat_match"};
constexpr std::array<std::string_view, 3> kTrueBlankCapturePointKits{"combat_weapons", "combat_match", "combat_capture_point"};
constexpr std::array<std::string_view, 3> kTrueBlankPayloadKits{"combat_weapons", "combat_match", "combat_payload"};
constexpr std::string_view kTrueBlankNext = "Build your map on the floor, then Save to keep it; Export writes it for the game.";

// A true blank's shell: what every match-capable level carries for the engine to load and spawn
// (TRUEBLANK_DESIGN 2.1), plus the gameplay hosts no kit supplies, and what those reach.
constexpr std::array<std::string_view, 6> kCoreTypes{"CR15NetSpectatorCameraCR", "CR15NetBalanceSettingsCR", "CR15NetPooledActorCR",
                                                     "CLegacyCameraDataCR",      "CMaterialTypeCR",          "CStaticRaycastCR"};
// Never in a true blank: the game allows one metrics system (global_mp's), and the resource loader and the mirror
// would bring the source's lobby back.
// Each true blank source's CLegacyCameraDataCR host (TRUEBLANK_DESIGN 2.2). The editor reads no record of that
// table, so carried_type cannot find it.
constexpr std::array<std::pair<std::string_view, u64>, 3> kLegacyCameraHosts{
    {{"mpl_lobby_b2", 0xE261E0BE31D7A051}, {"mpl_arena_a", 0x9700BB897C628647}, {"mpl_combat_dyson", 0x7672AE24C9051B29}}};
// A mode's game objects that the closure would prune as scenery. Social_2.0 exits as multiplayer begins without the
// lobby's glow card: the blank plus only that card spawned, and without it every launch exited at enable. The
// lobby's frisbee goes with it: deleting the frisbee deletes the card too. Both are sunk out of sight instead.
constexpr std::array<std::pair<std::string_view, u64>, 2> kModeRequiredHosts{
    {{"mpl_lobby_b2", 0x8825E75EEDB08B7E}, {"mpl_lobby_b2", 0x3D385E9C2F7E1C23}}};
constexpr std::string_view kFloorName = "blank_floor";
constexpr std::string_view kRoomName = "blank_room";
constexpr std::string_view kRebuilding = "The editor is rebuilding its templates from your game files; try again when that finishes.";
constexpr std::array<std::string_view, 3> kCoreForbidden{"CR15NetMetricsCR", "CResourceLoaderCR", "CR15NetCustomizationCR"};
// What only a source level's scenery carries: effects, decals, glow cards, sound, posters, screens and occluders.
// A true blank's required pieces carry none of them.
constexpr std::array<std::string_view, 13> kDonorOnlyTypes{
    "CParticleEffectCR", "CDecalCR", "CBillboardCR", "CR15NetDynamicPosterCR", "COccluderMeshCR", "CCanvasUICR",
    "CSharedCanvasUICR", "CR15UIPage2CR", "CAmbientSoundCR", "CSoundCR",
    "CR15NetCustomizationCR", "CResourceLoaderCR", "CR15NetMetricsCR"};
// Of those, what a player sees. A sound host a kept script's DLL names stays (its row plays only when the script
// asks), so the map's check is on these.
constexpr std::span<const std::string_view> kDonorVisibleTypes{kDonorOnlyTypes.data(), 8};

// Stock has no deathmatch round script, yet the shell's spawn manager and level script reach the mode host's
// `gamemode_script` component (COMBATBLANK); this authored one answers them with no objective.
constexpr std::array kDeathmatchGraphs{TemplateGraphRecipe{"deathmatch_round.graph", 0xB5E090A5DA5234B5ull}};

constexpr std::array kRecipes{
    TemplateRecipe{"blank_arena", "Blank arena",
                   "An empty room with everything an arena match needs to run.",
                   "Inside: the arena match (both goals, the disc, the match rules, the team and spectator spawn points "
                   "and the scripts that run each round) and the arena launch tubes (the ten tubes with their doors, "
                   "launchers and sounds), each where the game's own arena has it.",
                   "Build your arena around these pieces, then delete the room; it is only there to stand in. "
                   "Save to keep your map; Export writes it for the game.",
                   Mode::Arena, "mpl_arena_a", kArenaKits, kArenaLighting, kArenaGoalSurround},
    TemplateRecipe{"blank_combat", "Combat map: deathmatch (no objective)",
                   "An empty room with everything a combat match needs to run, with no objective. Its parent level is the war room "
                   "(Level Rules > Parent), so you do not place one.",
                   "Inside: the combat weapons (all eight gun types for every player, with their equipment and "
                   "weapon balance) and the combat match (the match rules, the loadout terminal and its screens, and "
                   "both teams' spawn points), each where the game's own Dyson map has it, and the combat chassis zones "
                   "(the two zones a player walks into to change between the combat and the arena body), where the "
                   "game's own combat lobby has them.",
                   "Build your map around these pieces and move Blue entry 1-3 and Orange entry 1-3 (where the spawn orbs "
                   "land players) onto your floor, then delete the room; it is only there to stand in. "
                   "Save to keep your map; Export writes it for the game.",
                   Mode::Combat, "mpl_combat_dyson", kCombatKits, kCombatLighting, {}, kCombatEntries, {}, false, kDeathmatchGraphs},
    TemplateRecipe{"combat_capture_point", "Combat map: capture point",
                   "An empty room with everything a capture point match needs to run: teams score by holding the capture "
                   "zone. Its parent level is the war room (Level Rules > Parent), so you do not place one.",
                   "Inside: the combat weapons, the combat match (the match rules, the loadout terminal and both teams' "
                   "spawn points) and the capture point (the capture zone), each where the game's own Dyson map has it, "
                   "and the combat chassis zones (the two zones a player walks into to change between the combat and "
                   "the arena body), where the game's own combat lobby has them.",
                   "Move Blue entry 1-3 and Orange entry 1-3 (where the spawn orbs land players) and the capture zone "
                   "onto your floor, then delete the room; it is only there to stand in. Export marks the map as "
                   "capture point, so the map loader runs it under your own map name.",
                   Mode::Combat, "mpl_combat_dyson", kCapturePointKits, kCombatLighting, {}, kCombatEntries},
    // Dyson, not Fission, is the base: Fission has no measured lightmap chart and none of the spawn orb entries.
    // The game runs payload only on its payload levels, so the no-loader name is Fission's.
    TemplateRecipe{"combat_payload", "Combat map: payload",
                   "An empty room with everything a payload match needs to run: teams push the payload cart along its "
                   "track to the end goal. Its parent level is the war room (Level Rules > Parent), so you do not place one.",
                   "Inside: the combat weapons and the combat match (the match rules, the loadout terminal and both teams' "
                   "spawn points), each where the game's own Dyson map has it, the payload (the cart and the track points "
                   "it rides from start to end goal), laid out as the game's own Fission map has it, and the combat "
                   "chassis zones (the two zones a player walks into to change between the combat and the arena body), "
                   "where the game's own combat lobby has them.",
                   "Move Blue entry 1-3 and Orange entry 1-3 (where the spawn orbs land players), the cart and its track "
                   "points onto your floor, then delete the room; it is only there to stand in. Export marks the map as "
                   "payload, so the map loader runs it under your own map name.",
                   Mode::Combat, "mpl_combat_dyson", kPayloadKits, kCombatLighting, {}, kCombatEntries, "mpl_combat_fission"},
    TemplateRecipe{"blank_social", "Blank social",
                   "An empty room with everything a social lobby needs to load.",
                   "Inside: the social spawns (the lobby's spawn points, its spectator camera and its settings), "
                   "where the game's own lobby has them.",
                   "Build your social space around the spawn points, then delete the room; it is only there to stand in. "
                   "Save to keep your map; Export writes it for the game.",
                   Mode::Social, "mpl_lobby_b2", kSocialKits, kSocialLighting},
    TemplateRecipe{"true_blank_social", "True blank: social",
                   "Only what a social lobby needs to load and spawn players: an open floor under the sky and the sun.",
                   "Inside: the social spawns (the lobby's spawn points, its spectator camera and its settings) and the "
                   "few objects the game needs in every level. Nothing else from the game's lobby.",
                   kTrueBlankNext, Mode::Social, "mpl_lobby_b2", kSocialKits, kSocialLighting, {}, {}, {}, true},
    TemplateRecipe{"true_blank_arena", "True blank: arena",
                   "Only what an arena match needs to load and run: an open floor under the sky and the sun.",
                   "Inside: the arena match (both goals, the disc, the match rules, the team and spectator spawn points "
                   "and the scripts that run each round) and the few objects the game needs in every level. No launch "
                   "tubes: add them from Library > Gameplay if you want them.",
                   kTrueBlankNext, Mode::Arena, "mpl_arena_a", kTrueBlankArenaKits, kArenaLighting, {}, {}, {}, true},
    TemplateRecipe{"true_blank_combat", "True blank: combat deathmatch",
                   "Only what a combat match needs to load and run, with no objective: an open floor under the sky and the "
                   "sun. Its parent level is the war room (Level Rules > Parent).",
                   "Inside: the combat weapons (every gun type for every player, with their equipment and weapon balance), "
                   "the combat match (the match rules, the loadout terminal and both teams' spawn points) and the few objects "
                   "the game needs in every level.",
                   "Move Blue entry 1-3 and Orange entry 1-3 (where the spawn orbs land players) where you want them. "
                   "Save to keep your map; Export writes it for the game.",
                   Mode::Combat, "mpl_combat_dyson", kTrueBlankCombatKits, kCombatLighting, {}, kCombatEntries, {}, true,
                   kDeathmatchGraphs},
    TemplateRecipe{"true_blank_capture_point", "True blank: combat capture point",
                   "Only what a capture point match needs to load and run: an open floor under the sky and the sun. Its "
                   "parent level is the war room (Level Rules > Parent).",
                   "Inside: the combat weapons, the combat match, the capture point (the capture zone) and the few objects "
                   "the game needs in every level.",
                   "Move Blue entry 1-3 and Orange entry 1-3 (where the spawn orbs land players) and the capture zone where "
                   "you want them. Export marks the map as capture point, so the map loader runs it under your own map name.",
                   Mode::Combat, "mpl_combat_dyson", kTrueBlankCapturePointKits, kCombatLighting, {}, kCombatEntries, {}, true},
    TemplateRecipe{"true_blank_payload", "True blank: combat payload",
                   "Only what a payload match needs to load and run: an open floor under the sky and the sun. Its parent "
                   "level is the war room (Level Rules > Parent).",
                   "Inside: the combat weapons, the combat match, the payload (the cart and its track points, laid out as "
                   "the game's own Fission map has it) and the few objects the game needs in every level.",
                   "Move Blue entry 1-3 and Orange entry 1-3 (where the spawn orbs land players), the cart and its track "
                   "points where you want them. Export marks the map as payload, so the map loader runs it under your own map name.",
                   Mode::Combat, "mpl_combat_dyson", kTrueBlankPayloadKits, kCombatLighting, {}, kCombatEntries, "mpl_combat_fission", true},
};
// Each starter is a blank's recipe with its own words and steps, so it is cut from the same stock references.
constexpr std::array kStarterRecipes{
    TemplateRecipe{"starter_arena", "Starter arena",
                   "A ready-to-play arena: the blank arena's room with lights and a first-to-five scoring script.",
                   "Inside: the arena match (both goals, the disc, the match rules, the team and spectator spawn points "
                   "and the scripts that run each round), the arena launch tubes, four lights over the pitch and a "
                   "rules script that ends the match when a team scores five goals.",
                   "Play it as it is, then change it: recolour the lights or set another score in "
                   "Map settings > Game mode. Save to keep your map; Export writes it for the game.",
                   Mode::Arena, "mpl_arena_a", kArenaKits, kArenaLighting, kArenaGoalSurround,
                   {}, {}, false, {}, "starter_arena.ops.json"},
    // The tutorial/challenge template (FA-MODE-11). No stock starter graph orders checkpoints, so any order counts.
    TemplateRecipe{"course", "Course",
                   "A challenge course on an open floor: three checkpoints to reach before the round timer runs out.",
                   "Inside: the arena match and the few objects the game needs in every level, three checkpoints from the "
                   "Library, a five-minute round timer and a screen that shows a message as each checkpoint is reached.",
                   "Move the checkpoints along your course and build the course between them. Change the time or the "
                   "messages in Map settings > Game mode. Save to keep your map; Export writes it for the game.",
                   Mode::Arena, "mpl_arena_a", kTrueBlankArenaKits, kArenaLighting, {}, {}, {}, true, {}, "course.ops.json"},
};

constexpr f32 kTile = 4.f;
constexpr f32 kFloorMargin = 4.f;
constexpr f32 kFloorThickness = 0.5f;
constexpr f32 kFloorGrey = 0.2f;   // darker than a new shape (kDefaultImportAlbedo), so shapes stand out on it
constexpr f32 kSunHeading = 0.52359878f;    // 30 degrees off the axes, so two sides of a box never catch it alike
// The fill light stands far off, low and against the sun, so it lights every box on the floor from the same side.
constexpr f32 kFillDistance = 200.f, kFillFade = 800.f;
constexpr Vec3 kFillTowards{0.967f, 0.25f, 0.05f};
constexpr f32 kFillShare = 0.5f;   // of the sun's light
constexpr const char* kFillName = "Fill light";
constexpr f32 kSunRadiusDeg = 3.f;   // soft shadows: the launch tube doors hang over 20 m above the floor
constexpr f32 kProbeEyeHeight = 1.7f;
constexpr f32 kOutOfSightDepth = 500.f;

Status refuse(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

template <typename T>
Result<T> refused(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

// The pieces a player meets: where they spawn (a combat map's 200 series is the shared pool),
// the goals and the disc. Spectator seats and the protected arena spawns are not in the room.
bool in_play(const model::gameplay::Spawn& s, Mode mode) {
    if (s.kind == SpawnKind::Primary) return true;
    if (s.kind != SpawnKind::Team) return false;
    return s.team != Team::Spectator || mode == Mode::Combat;
}

// The component systems of a combat objective: the capture volume, the payload and its track.
std::vector<CsNameHash> objective_systems() {
    std::vector<CsNameHash> out;
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == "CR15NetCaptureVolumeCRWin10" || e.type_name == "CR15NetPayloadCRWin10"
            || e.type_name == "CR15TrackPointCRWin10") {
            out.push_back(e.system);
        }
    }
    return out;
}

using OwnerReferences = std::unordered_map<u64, std::vector<u64>>;

// The actors each stock record names besides its owner, by owner: those of every carried CR file, and
// of the connected-actor tables (a UI page's) wherever they are. The engine binds them with the record
// and fails the page on a missing one (cr15uipagecs.cpp:62). The import models the arena's UI page
// rather than carrying it, so those tables are read from the source level's stock bytes.
Result<OwnerReferences> record_references(const EditorController& c, std::string_view level) {
    OwnerReferences refs;
    std::unordered_set<std::string> seen;
    if (const model::CarriedSet* carried = c.validation_context().carried) {
        Result<std::vector<model::CarriedBlob>> blobs = persist::resolve_carried(*carried, c.session().corpus());
        if (!blobs.has_value()) {
            return Result<OwnerReferences>(std::vector<Diagnostic>(blobs.diagnostics().begin(), blobs.diagnostics().end()));
        }
        for (const model::CarriedBlob& blob : blobs.value()) {
            if (!blob.file->type_name.ends_with("CRWin10")) continue;
            codecs::collect_record_references(blob.file->type_name, blob.bytes, refs);
            seen.insert(blob.file->type_name);
        }
    }
    for (std::string_view type : codecs::kConnectedActorTables) {
        if (seen.contains(std::string(type))) continue;
        const fs::path stock = c.session().corpus() / type / (std::string(level) + ".bin");
        if (!fs::exists(stock)) continue;
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(stock);
        if (!bytes.has_value()) {
            return Result<OwnerReferences>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        }
        if (!codecs::decode_record_spans(type, bytes.value())) {
            return refused<OwnerReferences>("TEMPLATE.UNREADABLE_CONNECTIONS",
                                            echo::path_utf8(stock) + " does not decode, so the actors its records need are unknown.");
        }
        codecs::collect_record_references(type, bytes.value(), refs);
    }
    return Result<OwnerReferences>(std::move(refs));
}

// The actors a script row's actordata names (CScriptCR actordata.actor_name): the script finds them by id
// when it starts, so a kept script keeps them.
std::vector<u64> script_targets(const model::ComponentInstance& script) {
    std::vector<u64> out;
    Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(script.system, "actordata", "actor_name");
    if (!ref.has_value()) return out;
    for (const model::FieldValue* v : model::NestedAccess::read(script, ref.value())) {
        if (const auto* sym = std::get_if<Symbol64>(&v->v)) out.push_back(static_cast<u64>(*sym));
        else if (const auto* raw = std::get_if<u64>(&v->v)) out.push_back(*raw);
    }
    return out;
}

// A networked game object (CR15Net*: the goals' holo bits, the disc holders): server and clients
// match it by id, so it is part of the match, not scenery.
bool networked(const model::ComponentInstance& c) {
    const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
    return e != nullptr && e->type_name.starts_with("CR15Net");
}

// The first of `types` (CR type names without their platform suffix) that one of the actor's components has.
std::optional<std::string_view> carried_type(const model::Actor& a, std::span<const std::string_view> types) {
    for (const model::ComponentInstance& c : a.components) {
        const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
        if (e == nullptr) continue;
        for (const std::string_view type : types) {
            if (e->type_name.starts_with(type)) return type;
        }
    }
    return std::nullopt;
}

// The source actors each script's DLL names. ExternalScript* nodes find their target by a name compiled into
// the script (a nodeid, or an alias of the actor table such as utility_spawner), not through actordata, so a
// kept script naming an actor the map dropped fails as it runs.
using ScriptTargets = std::unordered_map<u64, std::vector<u64>>;

// A name a script may use for an actor of `doc` (its nodeid, or an actor-table alias) -> the nodeid it resolves to.
Result<std::unordered_map<u64, u64>> script_actor_names(const model::Document& doc) {
    std::unordered_map<u64, u64> actor_of;
    for (const model::Actor& a : doc.actors) actor_of.emplace(static_cast<u64>(a.nodeid), static_cast<u64>(a.nodeid));
    const model::Resource* table = codecs::table_state(doc, codecs::actor_table_emitter().type_name);
    if (const auto* body = table != nullptr ? std::get_if<model::OpaqueBody>(&table->body) : nullptr) {
        Result<codecs::ActorTable> state = codecs::actor_table_state_from_body(*body);
        if (!state.has_value()) return Result<std::unordered_map<u64, u64>>(std::vector<Diagnostic>(state.diagnostics().begin(), state.diagnostics().end()));
        for (const codecs::ActorAlias& alias : state.value().aliases) {
            if (actor_of.contains(static_cast<u64>(alias.target))) actor_of.emplace(static_cast<u64>(alias.alias), static_cast<u64>(alias.target));
        }
    }
    return Result<std::unordered_map<u64, u64>>(std::move(actor_of));
}

Result<ScriptTargets> dll_targets_by_name(const fs::path& corpus, const std::unordered_map<u64, u64>& actor_of, std::span<const u64> assets) {
    ScriptTargets out;
    for (const u64 asset : assets) {
        if (out.contains(asset)) continue;
        Result<std::optional<std::vector<u8>>> dll = script::stock_script_dll(corpus, asset);
        if (!dll.has_value()) return Result<ScriptTargets>(std::vector<Diagnostic>(dll.diagnostics().begin(), dll.diagnostics().end()));
        std::vector<u64>& targets = out[asset];
        if (!dll.value()) continue;
        const std::vector<u8>& bytes = *dll.value();
        for (std::size_t i = 0; i + sizeof(u64) <= bytes.size(); ++i) {
            u64 word;
            std::memcpy(&word, bytes.data() + i, sizeof word);
            const auto actor = actor_of.find(word);
            if (actor != actor_of.end() && std::ranges::find(targets, actor->second) == targets.end()) targets.push_back(actor->second);
        }
    }
    return Result<ScriptTargets>(std::move(out));
}

Result<ScriptTargets> script_dll_targets(const fs::path& corpus, const model::Document& doc, std::span<const u64> assets) {
    Result<std::unordered_map<u64, u64>> names = script_actor_names(doc);
    if (!names.has_value()) return Result<ScriptTargets>(std::vector<Diagnostic>(names.diagnostics().begin(), names.diagnostics().end()));
    return dll_targets_by_name(corpus, names.value(), assets);
}

// Kept (core: see kCoreTypes): every actor that draws nothing, every gameplay host, every script host, every networked game
// object and the recipe's `surround` (the goal meshes), then the parents and the references of
// everything kept (its fields, its scripts' actor parameters, the actors its scripts' DLLs name and its records'
// connections), the actors the kits' scripts name and every script host whose DLL names a kit goal, until nothing
// more is added. An actor a kit supplies is never kept: the kit inserts it with what it needs.
// Everything else is scenery.
std::vector<u64> kept_nodeids(const model::Document& doc, const OwnerReferences& record_refs,
                              const std::unordered_set<u64>& kit_supplied, std::span<const u64> surround, bool core,
                              const ScriptTargets& dll_targets, std::span<const u64> kit_scripts,
                              std::span<const u64> mode_required, const std::unordered_set<u64>& kit_goals) {
    std::unordered_map<u64, std::size_t> by_nodeid;
    std::unordered_map<u32, std::size_t> by_id;
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        by_nodeid.emplace(static_cast<u64>(doc.actors[i].nodeid), i);
        by_id.emplace(static_cast<u32>(doc.actors[i].id), i);
    }
    std::vector<bool>        kept(doc.actors.size());
    std::vector<std::size_t> pending;
    // A true blank takes none of the source's scenery unless a kept script's DLL names it: a compiled-in target the
    // level lacks fails as the script runs.
    const auto keep = [&](std::size_t i, bool required = false) {
        if (core && !required && carried_type(doc.actors[i], kDonorOnlyTypes)) return;
        if (!kept[i] && !kit_supplied.contains(static_cast<u64>(doc.actors[i].nodeid))) {
            kept[i] = true;
            pending.push_back(i);
        }
    };
    std::unordered_set<u32> script_hosts;
    std::unordered_map<u32, std::vector<u64>> running;
    for (const persist::ScriptRow& row : persist::script_rows(doc)) {
        script_hosts.insert(static_cast<u32>(row.actor));
        if (row.on) running[static_cast<u32>(row.actor)].push_back(row.asset);
    }
    const auto keep_named_by = [&](u64 asset) {
        const auto targets = dll_targets.find(asset);
        if (targets == dll_targets.end()) return;
        for (const u64 nodeid : targets->second) keep(by_nodeid.at(nodeid), true);
    };
    // The level opens without a kit piece's subtree, so nothing below one can be kept.
    const auto under_kit = [&](const model::Actor& a) {
        for (std::optional<ActorId> p = a.parent; p;) {
            const auto up = by_id.find(static_cast<u32>(*p));
            if (up == by_id.end()) return false;
            const model::Actor& parent = doc.actors[up->second];
            if (kit_supplied.contains(static_cast<u64>(parent.nodeid))) return true;
            p = parent.parent;
        }
        return false;
    };
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        const model::Actor& a = doc.actors[i];
        const bool scripted = script_hosts.contains(static_cast<u32>(a.id)) || std::ranges::any_of(a.components, networked);
        const bool gameplay = model::is_gameplay_host(a) || persist::gameplay_host_status(doc, a);
        // A combat level's spawn orbs carry players to their entries, so a true blank keeps them and their locators.
        const auto spawn_orb = [&] {
            return script_hosts.contains(static_cast<u32>(a.id))
                   && !persist::script_actordata_targets(doc, static_cast<u64>(a.nodeid), kSpawnOrbScript).empty();
        };
        if (core ? (carried_type(a, kCoreTypes) || gameplay || spawn_orb()) && !under_kit(a)
                 : actor_model_asset(a) == 0 || gameplay || (scripted && !under_kit(a))) {
            keep(i);
        }
    }
    for (const u64 nodeid : surround) {
        if (const auto r = by_nodeid.find(nodeid); r != by_nodeid.end()) keep(r->second);
    }
    for (const u64 asset : kit_scripts) keep_named_by(asset);
    for (const u64 nodeid : mode_required) {
        if (const auto r = by_nodeid.find(nodeid); r != by_nodeid.end()) keep(r->second, true);
    }
    const auto script_table = std::ranges::find(codecs::cr_emitters(), "CScriptCRWin10", &codecs::CrEmitter::type_name);
    const auto drain = [&] {
        while (!pending.empty()) {
            const model::Actor& a = doc.actors[pending.back()];
            pending.pop_back();
            if (a.parent) {
                if (const auto p = by_id.find(static_cast<u32>(*a.parent)); p != by_id.end()) keep(p->second);
            }
            if (const auto scripts = running.find(static_cast<u32>(a.id)); scripts != running.end()) {
                for (const u64 asset : scripts->second) keep_named_by(asset);
            }
            for (const model::ComponentInstance& comp : a.components) {
                for (const auto& [field, value] : comp.fields) {
                    const auto* sym = std::get_if<Symbol64>(&value.v);
                    if (sym == nullptr) continue;
                    if (const auto r = by_nodeid.find(static_cast<u64>(*sym)); r != by_nodeid.end()) keep(r->second);
                }
                if (script_table == codecs::cr_emitters().end() || comp.system != script_table->system) continue;
                // The script finds its parameters by id as it runs, like a DLL's compiled-in names: a combat spawn point's
                // sound locator and the effect it shows as a player spawns.
                for (const u64 target : script_targets(comp)) {
                    if (const auto r = by_nodeid.find(target); r != by_nodeid.end()) keep(r->second, true);
                }
            }
            if (const auto refs = record_refs.find(static_cast<u64>(a.nodeid)); refs != record_refs.end()) {
                for (const u64 nodeid : refs->second) {
                    if (const auto r = by_nodeid.find(nodeid); r != by_nodeid.end()) keep(r->second);
                }
            }
        }
    };
    // A script whose DLL names a goal reacts to it scoring (the goal's explosion and its sound), so its host stays
    // with its effects and sounds.
    const auto names_a_goal = [&](u64 asset) {
        const auto targets = dll_targets.find(asset);
        return targets != dll_targets.end() && std::ranges::any_of(targets->second, [&](u64 n) { return kit_goals.contains(n); });
    };
    for (bool grew = true; grew;) {
        drain();
        grew = false;
        for (std::size_t i = 0; i < doc.actors.size(); ++i) {
            const model::Actor& a = doc.actors[i];
            if (kept[i] || kit_supplied.contains(static_cast<u64>(a.nodeid)) || under_kit(a)) continue;
            if (core && carried_type(a, kCoreForbidden)) continue;
            const auto scripts = running.find(static_cast<u32>(a.id));
            if (scripts == running.end()) continue;
            if (std::ranges::any_of(scripts->second, names_a_goal)) {
                keep(i, true);
                grew = true;
            }
        }
    }
    std::vector<u64> out;
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        if (kept[i]) out.push_back(static_cast<u64>(doc.actors[i].nodeid));
    }
    std::sort(out.begin(), out.end());
    return out;
}

void grow(Aabb& box, const Vec3& p) {
    box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
    box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
}

f32 round_out(f32 v, bool up) { return up ? std::ceil(v * 2.f) / 2.f : std::floor(v * 2.f) / 2.f; }

// Arena play is zero-g: the room surrounds the pieces. The other modes walk: the floor sits just
// under the lowest spawn and the room leaves head room above the highest.
Aabb room_around(const Aabb& pieces, Mode mode) {
    constexpr f32 kSide = 6.f, kHeadRoom = 8.f, kUnderFoot = 0.1f;
    Aabb room = pieces;
    room.lo.x -= kSide;
    room.hi.x += kSide;
    room.lo.z -= kSide;
    room.hi.z += kSide;
    if (mode == Mode::Arena) {
        room.lo.y -= kSide;
        room.hi.y += kSide;
        // The spawns sit in a line down the long axis; without this the room is a corridor.
        const f32 across = (room.hi.z - room.lo.z) / 4;
        for (f32 Vec3::*axis : {&Vec3::x, &Vec3::y}) {
            const f32 grow_by = std::max(0.f, across - (room.hi.*axis - room.lo.*axis)) / 2;
            room.lo.*axis -= grow_by;
            room.hi.*axis += grow_by;
        }
    } else {
        room.lo.y -= kUnderFoot;
        room.hi.y += kHeadRoom;
    }
    return {{round_out(room.lo.x, false), mode == Mode::Arena ? round_out(room.lo.y, false) : room.lo.y, round_out(room.lo.z, false)},
            {round_out(room.hi.x, true), round_out(room.hi.y, true), round_out(room.hi.z, true)}};
}

void put_float(std::ostream& out, f32 v) {
    char text[32];
    const auto end = std::to_chars(text, text + sizeof text, v).ptr;
    out << '\t' << std::string_view(text, static_cast<std::size_t>(end - text));
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    for (std::size_t start = 0;;) {
        const std::size_t tab = line.find('\t', start);
        cells.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) return cells;
        start = tab + 1;
    }
}

bool parse_floats(std::span<const std::string_view> cells, std::span<f32> out) {
    if (cells.size() != out.size()) return false;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto [end, ec] = std::from_chars(cells[i].data(), cells[i].data() + cells[i].size(), out[i]);
        if (ec != std::errc{} || end != cells[i].data() + cells[i].size()) return false;
    }
    return true;
}

void put_nodeid(std::ostream& out, u64 nodeid) { out << '\t' << foundation::HexKey(nodeid, foundation::k0xHex16Up); }

bool parse_nodeid(std::string_view cell, u64& nodeid) {
    const std::string_view hex = cell.starts_with("0x") ? cell.substr(2) : std::string_view{};
    const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), nodeid, 16);
    return !hex.empty() && ec == std::errc{} && ptr == hex.data() + hex.size();
}

bool runs_scripts(const model::Actor& a) {
    return std::any_of(a.components.begin(), a.components.end(), [](const model::ComponentInstance& c) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(c.system);
        return emitter != nullptr && emitter->type_name == "CScriptCRWin10";
    });
}

// The source's orb layout scaled per axis into the room, about its centre, so each team keeps its side
// and the stock spacing pattern, and every entry stands kEntryWallMargin off the walls.
Result<std::vector<TemplateEntry>> derive_entries(const model::Document& doc, std::span<const u64> locators,
                                                  std::span<const u64> keep, const Aabb& room) {
    std::vector<TemplateEntry> entries;
    if (locators.empty()) return entries;
    std::unordered_map<u64, const model::Actor*> kept;
    for (const model::Actor& a : doc.actors) {
        if (std::binary_search(keep.begin(), keep.end(), static_cast<u64>(a.nodeid))) kept.emplace(static_cast<u64>(a.nodeid), &a);
    }
    std::unordered_map<u64, std::vector<u64>> orb_targets;   // locator -> everything its orb's actordata names
    for (const model::Actor& a : doc.actors) {
        if (!kept.contains(static_cast<u64>(a.nodeid)) || !runs_scripts(a)) continue;
        const std::vector<u64> targets = persist::script_actordata_targets(doc, static_cast<u64>(a.nodeid), kSpawnOrbScript);
        for (const u64 locator : locators) {
            if (std::find(targets.begin(), targets.end(), locator) != targets.end()) orb_targets.emplace(locator, targets);
        }
    }
    f32 reach_x = 0, reach_z = 0;
    for (const u64 locator : locators) {
        const auto actor = kept.find(locator);
        if (actor == kept.end() || !orb_targets.contains(locator)) {
            return refused<std::vector<TemplateEntry>>("TEMPLATE.ENTRY", "The spawn orb destination " + shown_symbol(locator, &doc)
                + " is not a kept actor that a spawn orb names.");
        }
        reach_x = std::max(reach_x, std::abs(actor->second->transform.pos.x));
        reach_z = std::max(reach_z, std::abs(actor->second->transform.pos.z));
    }
    const Vec3 centre{(room.lo.x + room.hi.x) / 2, room.lo.y, (room.lo.z + room.hi.z) / 2};
    const f32  scale_x = reach_x > 0 ? std::max(0.f, (room.hi.x - centre.x - kEntryWallMargin) / reach_x) : 0.f;
    const f32  scale_z = reach_z > 0 ? std::max(0.f, (room.hi.z - centre.z - kEntryWallMargin) / reach_z) : 0.f;
    std::vector<std::pair<Vec3, TemplateEntry>> blue, orange;   // by the source position
    for (const u64 locator : locators) {
        const Vec3 stock = kept.at(locator)->transform.pos;
        TemplateEntry e{{}, locator, {centre.x + stock.x * scale_x, centre.y + kEntryLift, centre.z + stock.z * scale_z}, {}};
        for (const u64 target : orb_targets.at(locator)) {
            const auto other = kept.find(target);
            if (target == locator || other == kept.end()) continue;
            const Vec3 p = other->second->transform.pos;
            const f32  dx = p.x - stock.x, dy = p.y - stock.y, dz = p.z - stock.z;
            if (dx * dx + dy * dy + dz * dz <= kEntryFollowRadius * kEntryFollowRadius) e.followers.push_back(target);
        }
        std::sort(e.followers.begin(), e.followers.end());
        (stock.x > 0 ? blue : orange).emplace_back(stock, std::move(e));
    }
    // Stock orange mirrors blue across x = 0, so ordering both by z gives mirrored entries one number.
    const auto by_z = [](const auto& a, const auto& b) { return a.first.z < b.first.z; };
    std::sort(blue.begin(), blue.end(), by_z);
    std::sort(orange.begin(), orange.end(), by_z);
    for (auto [team, side] : {std::pair{"Blue", &blue}, std::pair{"Orange", &orange}}) {
        for (std::size_t i = 0; i < side->size(); ++i) {
            TemplateEntry& e = (*side)[i].second;
            e.label = std::string(team) + " entry " + std::to_string(i + 1);
            entries.push_back(std::move(e));
        }
    }
    return entries;
}

// One Move gesture for every entry with its followers and descendants, then the Hierarchy labels.
Status place_entries(EditorController& c, std::span<const TemplateEntry> entries) {
    if (entries.empty()) return {};
    std::unordered_map<u64, ActorId> by_nodeid;
    for (const model::Actor& a : c.document().actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), a.id);
    std::unordered_map<u32, Vec3> offset;
    std::vector<ActorId>          moved;
    for (const TemplateEntry& e : entries) {
        const auto locator = by_nodeid.find(e.locator);
        if (locator == by_nodeid.end()) return refuse("TEMPLATE.STALE", "The template's " + e.label + " is not in your game files. " + std::string(kRebuilding));
        const Vec3 from = model::find_actor(c.document(), locator->second)->transform.pos;
        const Vec3 delta{e.pos.x - from.x, e.pos.y - from.y, e.pos.z - from.z};
        moved.push_back(locator->second);
        offset.emplace(static_cast<u32>(locator->second), delta);
        for (const u64 follower : e.followers) {
            const auto id = by_nodeid.find(follower);
            if (id == by_nodeid.end()) return refuse("TEMPLATE.STALE", "A locator of the template's " + e.label + " is not in your game files. " + std::string(kRebuilding));
            moved.push_back(id->second);
            offset.emplace(static_cast<u32>(id->second), delta);
        }
    }
    c.begin_transform_preview(moved);
    for (const ActorId root : c.preview_roots()) {
        Transform to = model::find_actor(c.document(), root)->transform;
        const Vec3 delta = offset.at(static_cast<u32>(root));
        to.pos = {to.pos.x + delta.x, to.pos.y + delta.y, to.pos.z + delta.z};
        c.preview_transform(root, to);
    }
    if (Status committed = c.commit_transform(); !committed.ok()) return committed;
    for (const TemplateEntry& e : entries) {
        if (Status named = c.rename_actor(by_nodeid.at(e.locator), e.label); !named.ok()) return named;
    }
    return {};
}

}  // namespace

std::span<const TemplateRecipe> template_recipes() noexcept { return kRecipes; }
std::span<const TemplateRecipe> starter_recipes() noexcept { return kStarterRecipes; }

const std::string& no_loader_name(const MapTemplate& t) noexcept { return t.stock_name.empty() ? t.source : t.stock_name; }

std::string template_choice_text(const MapTemplate& t) {
    if (!t.lighting_refused.empty()) return unsupported_blank_text(t.lighting_refused);
    std::string text = t.description + '\n' + t.contents + '\n' + t.next;
    if (!t.warning.empty()) text += '\n' + t.warning;
    return text;
}

Result<MapTemplate> derive_template(const EditorController& c, const TemplateRecipe& recipe, std::span<const kits::Kit> kits) {
    const EditorSession& session = c.session();
    if (!session.is_open() || session.settings().level_name != recipe.source) {
        return refused<MapTemplate>("TEMPLATE.SOURCE", "Open " + std::string(recipe.source) + " before deriving "
                                                           + std::string(recipe.key) + " from it.");
    }
    const model::Document&            doc = c.document();
    const model::gameplay::Preset&    preset = model::gameplay::preset_of(recipe.mode);
    MapTemplate t;
    t.key = recipe.key;
    t.title = recipe.title;
    t.description = recipe.description;
    t.contents = recipe.contents;
    t.next = recipe.next;
    t.mode = preset.key;
    t.source = recipe.source;
    t.stock_name = recipe.stock_name;
    t.parent = preset.parent;
    std::unordered_map<u64, const model::Actor*> by_nodeid;
    for (const model::Actor& a : doc.actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);
    std::vector<const kits::Kit*>   recipe_kits;
    std::unordered_set<u64>         kit_supplied;
    std::unordered_set<std::string> kit_identities;   // the disc, a goal: a kit's piece the level may hold under another nodeid
    for (const std::string_view key : recipe.kits) {
        const auto kit = std::find_if(kits.begin(), kits.end(), [&](const kits::Kit& k) { return k.key == key; });
        if (kit == kits.end()) {
            return refused<MapTemplate>("TEMPLATE.KIT_UNKNOWN", std::string(recipe.key) + " is built with the kit " + std::string(key)
                                                                    + ", which data/kits does not have.");
        }
        for (const std::string& required : kit->requires_kits) {
            if (std::none_of(t.kits.begin(), t.kits.end(), [&](const TemplateKit& listed) { return listed.key == required; })) {
                return refused<MapTemplate>("TEMPLATE.KIT_ORDER", std::string(recipe.key) + " lists the kit " + std::string(key)
                                                                      + " without " + required + " before it, which it requires.");
            }
        }
        for (const kits::Member& m : kit->members) {
            kit_supplied.insert(m.nodeid);
            const auto source = by_nodeid.find(m.nodeid);
            const std::optional<std::string> identity =
                m.identity ? m.identity : source != by_nodeid.end() ? model::gameplay_identity(*source->second) : std::nullopt;
            if (identity) kit_identities.insert(*identity);
        }
        for (const kits::BalanceOwner& owner : kit->balance_owners) kit_supplied.insert(owner.nodeid);
        for (const auto& [alias, to] : kit->aliases) kit_supplied.insert(alias);
        Trs at = kit->anchor;
        at.scale = {1.f, 1.f, 1.f};
        t.kits.push_back({kit->key, at});
        recipe_kits.push_back(&*kit);
    }
    if (kit_supplied.contains(kArenaDisc)) kit_supplied.insert(kArenaParkedDisc);
    Result<OwnerReferences> record_refs = record_references(c, recipe.source);
    if (!record_refs.has_value()) {
        return Result<MapTemplate>(std::vector<Diagnostic>(record_refs.diagnostics().begin(), record_refs.diagnostics().end()));
    }
    for (const model::Actor& a : doc.actors) {
        const std::optional<std::string> identity = model::gameplay_identity(a);
        if (identity && kit_identities.contains(*identity)) kit_supplied.insert(static_cast<u64>(a.nodeid));
    }
    std::vector<u64> seeds(recipe.surround.begin(), recipe.surround.end());
    std::vector<u64> mode_required;
    if (recipe.core_shell) {
        for (const auto& [level, host] : kLegacyCameraHosts) {
            if (level == recipe.source) seeds.push_back(host);
        }
        mode_required = mode_required_hosts(recipe.source);
    }
    std::vector<u64>        kit_scripts;
    std::unordered_set<u64> kit_goals;
    for (const kits::Kit* kit : recipe_kits) {
        for (const kits::Script& s : kit->scripts) kit_scripts.push_back(s.asset);
        if (kit->source != recipe.source) continue;
        for (const kits::Member& m : kit->members) {
            if (kits::root_role(m.why) == kits::Role::Goal) kit_goals.insert(m.nodeid);
        }
    }
    std::vector<u64> script_assets = script::script_assets(doc);
    script_assets.insert(script_assets.end(), kit_scripts.begin(), kit_scripts.end());
    Result<ScriptTargets> dll_targets = script_dll_targets(session.corpus(), doc, script_assets);
    if (!dll_targets.has_value()) {
        return Result<MapTemplate>(std::vector<Diagnostic>(dll_targets.diagnostics().begin(), dll_targets.diagnostics().end()));
    }
    t.keep = kept_nodeids(doc, record_refs.value(), kit_supplied, seeds, recipe.core_shell, dll_targets.value(), kit_scripts,
                          mode_required, kit_goals);
    if (recipe.core_shell) {
        t.shell = "core";
        for (const u64 nodeid : t.keep) {
            if (const std::optional<std::string_view> type = carried_type(*by_nodeid.at(nodeid), kCoreForbidden)) {
                char text[32];
                std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(nodeid));
                return refused<MapTemplate>("TEMPLATE.CORE_FORBIDDEN", std::string(recipe.key) + ": the core shell reaches " + text
                                                                           + ", which carries " + std::string(*type) + ".");
            }
        }
    }
    for (const model::Actor& a : doc.actors) {
        if (kit_supplied.contains(static_cast<u64>(a.nodeid))) t.omit.push_back(static_cast<u64>(a.nodeid));
    }
    std::sort(t.omit.begin(), t.omit.end());
    // The level opens without each omitted actor's subtree, so the shell cannot hold anything below one.
    std::unordered_map<u32, const model::Actor*> by_id;
    for (const model::Actor& a : doc.actors) by_id.emplace(static_cast<u32>(a.id), &a);
    for (const u64 nodeid : t.keep) {
        for (const model::Actor* up = by_nodeid.at(nodeid); up->parent;) {
            up = by_id.at(static_cast<u32>(*up->parent));
            if (kit_supplied.contains(static_cast<u64>(up->nodeid))) {
                char text[96];
                std::snprintf(text, sizeof text, "0x%016llX lies under the kit piece 0x%016llX",
                              static_cast<unsigned long long>(nodeid), static_cast<unsigned long long>(up->nodeid));
                return refused<MapTemplate>("TEMPLATE.SHELL_UNDER_KIT", std::string(recipe.key) + ": the shell's " + text
                                                                            + ", which the level opens without.");
            }
        }
    }

    std::unordered_map<u32, const model::Actor*> actor_of;
    for (const model::Actor& a : doc.actors) actor_of.emplace(static_cast<u32>(a.id), &a);
    const auto pose_of = [&](ActorId id) { return actor_of.at(static_cast<u32>(id))->transform; };

    // The room holds the stock layout of every gameplay piece where the source level has it, so its
    // proportions are the source's: a combat map's objective sits as far from the spawns as it did. Each
    // kit inserts at its anchor, which puts its members at these stock poses.
    Aabb pieces{{INFINITY, INFINITY, INFINITY}, {-INFINITY, -INFINITY, -INFINITY}};
    for (ActorId id : gameplay_actors(doc, recipe.mode)) grow(pieces, pose_of(id).pos);
    // A kit from another level brings pieces the source does not have (the chassis zones a player walks into).
    // They land where insertion puts them: in the frame of the kit they require (K-14), else their own.
    for (std::size_t i = 0; i < recipe_kits.size(); ++i) {
        const kits::Kit& kit = *recipe_kits[i];
        if (kit.source == recipe.source) continue;
        Trs landing = t.kits[i].at;
        for (const std::string& required : kit.requires_kits) {
            for (std::size_t j = 0; j < i; ++j) {
                if (t.kits[j].key == required) landing = t.kits[j].at;
            }
        }
        Result<std::unique_ptr<importers::LoadedLevel>> kit_source = importers::import_level_document(session.corpus(), kit.source);
        if (!kit_source.has_value()) {
            return Result<MapTemplate>(std::vector<Diagnostic>(kit_source.diagnostics().begin(), kit_source.diagnostics().end()));
        }
        const kits::KitPlacement place = kits::kit_placement(kit.anchor, landing);
        // The room covers where players go: the kit's spatial roots and its forward spawns' landing spots, not the
        // off-map rooms a payload's progress display is rendered from.
        std::unordered_set<u64> landing_spots;
        for (const ForwardSpawn& spawn : forward_spawns(kit_source.value()->doc)) {
            for (const ForwardSpawnLanding& spot : spawn.landings) landing_spots.insert(spot.nodeid);
        }
        for (const kits::Member& m : kit.members) {
            const model::Actor* a = model::find_actor_by_nodeid(kit_source.value()->doc, static_cast<ActorNameHash>(m.nodeid));
            if (m.pose != kits::Pose::Placed || a == nullptr || a->parent) continue;
            const std::optional<kits::Role> role =
                kits::root_role(m.why);
            const bool spatial_root = role && kits::default_pose(*role) == kits::Pose::Placed;
            if (spatial_root || landing_spots.contains(m.nodeid)) grow(pieces, kits::place_point(place, a->transform.pos));
        }
    }

    if (!std::isfinite(pieces.lo.x)) {
        return refused<MapTemplate>("TEMPLATE.NO_PIECES", std::string(recipe.source) + " has no spawn points, goals or disc.");
    }
    t.box = room_around(pieces, recipe.mode);
    Result<std::vector<TemplateEntry>> entries = derive_entries(doc, recipe.entries, t.keep, t.box);
    if (!entries.has_value()) return Result<MapTemplate>(std::vector<Diagnostic>(entries.diagnostics().begin(), entries.diagnostics().end()));
    t.entries = std::move(entries.value());

    // The blank map keeps none of the source's lit props, so its new charts follow the source's measure.
    Result<codecs::ChartDensity> density = measure_chart_density(snapshot_for_export(session));
    if (!density.ok()) return Result<MapTemplate>(std::vector<Diagnostic>(density.diagnostics().begin(), density.diagnostics().end()));
    t.chart = density.value();
    t.lighting = recipe.lighting;
    t.ops = recipe.ops;
    for (const TemplateGraphRecipe& g : recipe.graphs) t.graphs.push_back({std::string(g.file), g.host});
    // A blank map has no lighting of its own until it bakes, so a source that cannot bake makes none.
    if (const BakeSupport support = bake_support(snapshot_for_export(session)); !support.lighting) {
        t.lighting_refused = support.reason;
        std::replace_if(t.lighting_refused.begin(), t.lighting_refused.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
    }
    return t;
}

std::vector<ActorId> gameplay_actors(const model::Document& doc, Mode mode) {
    const std::vector<CsNameHash> objectives = objective_systems();
    std::vector<ActorId>          out;
    for (const model::gameplay::Spawn& s : model::gameplay::read_gameplay(doc).spawns) {
        if (in_play(s, mode)) out.push_back(s.actor);
    }
    for (const model::Actor& a : doc.actors) {
        const std::optional<model::GameplayHost> host = model::is_gameplay_host(a);
        const bool objective = std::any_of(a.components.begin(), a.components.end(), [&](const model::ComponentInstance& c) {
            return std::find(objectives.begin(), objectives.end(), c.system) != objectives.end();
        });
        if (objective || (host && host->role != model::GameplayRole::SpawnPoint) || persist::gameplay_host_status(doc, a)) {
            out.push_back(a.id);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<ActorId> outside_room(const model::Document& doc, Mode mode, const Aabb& room) {
    std::vector<ActorId> out;
    for (ActorId id : gameplay_actors(doc, mode)) {
        const model::Actor* a = model::find_actor(doc, id);
        if (is_mode_required_host(static_cast<u64>(a->nodeid))) continue;   // sunk on purpose (sink_required_scenery)
        const Vec3 p = a->transform.pos;
        const bool inside = p.x >= room.lo.x && p.x <= room.hi.x && p.y >= room.lo.y && p.y <= room.hi.y && p.z >= room.lo.z
                         && p.z <= room.hi.z;
        if (!inside) out.push_back(id);
    }
    return out;
}

void write_template(std::ostream& out, const MapTemplate& t) {
    out << "# EditorMk2 map template. Generated from the game's own " << t.source
        << " by tools/make_templates; regenerate it rather than edit it.\n";
    const std::pair<const char*, const std::string*> fields[]{{"key", &t.key},   {"title", &t.title},   {"description", &t.description},
                                                              {"contents", &t.contents}, {"next", &t.next},
                                                              {"mode", &t.mode}, {"source", &t.source}, {"parent", &t.parent}};
    for (const auto& [key, value] : fields) {
        out << key;
        out << '\t';
        out << *value;
        out << '\n';
    }
    if (!t.stock_name.empty()) out << "stock_name\t" << t.stock_name << '\n';
    if (!t.shell.empty()) out << "shell\t" << t.shell << '\n';
    if (!t.ops.empty()) out << "ops\t" << t.ops << '\n';
    out << "box";
    for (f32 v : {t.box.lo.x, t.box.lo.y, t.box.lo.z, t.box.hi.x, t.box.hi.y, t.box.hi.z}) put_float(out, v);
    out << "\nchart";
    put_float(out, t.chart.texels_per_metre);
    out << '\t' << t.chart.pad_texels << '\n';
    if (!t.lighting.empty()) out << "lighting\t" << t.lighting << '\n';
    if (!t.lighting_refused.empty()) out << "lighting_refused\t" << t.lighting_refused << '\n';
    if (!t.warning.empty()) out << "warning\t" << t.warning << '\n';
    for (const TemplateKit& k : t.kits) {
        out << "kit\t" << k.key;
        for (f32 v : {k.at.pos.x, k.at.pos.y, k.at.pos.z, k.at.rot.x, k.at.rot.y, k.at.rot.z, k.at.rot.w}) put_float(out, v);
        out << '\n';
    }
    for (const TemplateEntry& e : t.entries) {
        out << "entry\t" << e.label;
        put_nodeid(out, e.locator);
        for (f32 v : {e.pos.x, e.pos.y, e.pos.z}) put_float(out, v);
        for (const u64 follower : e.followers) put_nodeid(out, follower);
        out << '\n';
    }
    for (const TemplateGraph& g : t.graphs) {
        out << "graph\t" << g.file;
        put_nodeid(out, g.host);
        out << '\n';
    }
    for (const auto& [tag, nodeids] : {std::pair{"omit", &t.omit}, std::pair{"keep", &t.keep}}) {
        for (u64 nodeid : *nodeids) out << tag << '\t' << foundation::HexKey(nodeid, foundation::k0xHex16Up) << '\n';
    }
}

Result<MapTemplate> parse_template(std::string_view text) {
    MapTemplate t;
    bool        has_box = false;
    bool        has_chart = false;
    std::size_t line_number = 0;
    for (std::size_t start = 0; start < text.size();) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        start = end + 1;
        ++line_number;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> cells = split_tabs(line);
        const std::string_view tag = cells.front();
        const auto bad = [&] {
            return refused<MapTemplate>("TEMPLATE.PARSE", "Line " + std::to_string(line_number) + " of the template does not read as '"
                                                              + std::string(tag) + "'.");
        };
        const auto text_field = [&](std::string& into) {
            if (cells.size() != 2) return false;
            into = cells[1];
            return true;
        };
        if (tag == "key" ? !text_field(t.key)
            : tag == "title" ? !text_field(t.title)
            : tag == "description" ? !text_field(t.description)
            : tag == "contents" ? !text_field(t.contents)
            : tag == "next" ? !text_field(t.next)
            : tag == "mode" ? !text_field(t.mode)
            : tag == "source" ? !text_field(t.source)
            : tag == "parent" ? !text_field(t.parent)
            : tag == "stock_name" ? !text_field(t.stock_name)
            : tag == "lighting_refused" ? !text_field(t.lighting_refused)
            : tag == "lighting" ? !text_field(t.lighting)
            : tag == "warning" ? !text_field(t.warning)
            : tag == "shell" ? !text_field(t.shell)
            : tag == "ops" ? !text_field(t.ops)
            : false) {
            return bad();
        }
        if (tag == "box") {
            std::array<f32, 6> v{};
            if (!parse_floats(std::span(cells).subspan(1), v)) return bad();
            t.box = {{v[0], v[1], v[2]}, {v[3], v[4], v[5]}};
            has_box = true;
        } else if (tag == "chart") {
            std::array<f32, 1> density{};
            u32 pad{};
            const std::string_view pad_text = cells.size() == 3 ? cells[2] : std::string_view{};
            const auto [pad_end, pad_ec] = std::from_chars(pad_text.data(), pad_text.data() + pad_text.size(), pad);
            const bool read = cells.size() == 3 && parse_floats(std::span(cells).subspan(1, 1), density) && !pad_text.empty()
                              && pad_ec == std::errc{} && pad_end == pad_text.data() + pad_text.size();
            if (!read || !(density[0] > 0.f)) return bad();
            t.chart = {density[0], pad};
            has_chart = true;
        } else if (tag == "kit") {
            std::array<f32, 7> v{};
            if (cells.size() < 2 || cells[1].empty() || !parse_floats(std::span(cells).subspan(2), v)) return bad();
            TemplateKit k{std::string(cells[1]), {}};
            k.at.pos = {v[0], v[1], v[2]};
            k.at.rot = {v[3], v[4], v[5], v[6]};
            k.at.scale = {1.f, 1.f, 1.f};
            t.kits.push_back(std::move(k));
        } else if (tag == "entry") {
            // entry <label> <locator> <x> <y> <z> <follower>...
            TemplateEntry e;
            std::array<f32, 3> at{};
            if (cells.size() < 6 || cells[1].empty() || !parse_nodeid(cells[2], e.locator) || !parse_floats(std::span(cells).subspan(3, 3), at)) {
                return bad();
            }
            e.label = cells[1];
            e.pos = {at[0], at[1], at[2]};
            for (std::size_t i = 6; i < cells.size(); ++i) {
                if (!parse_nodeid(cells[i], e.followers.emplace_back())) return bad();
            }
            t.entries.push_back(std::move(e));
        } else if (tag == "graph") {
            // graph <file> <host>
            TemplateGraph g;
            if (cells.size() != 3 || cells[1].empty() || !parse_nodeid(cells[2], g.host)) return bad();
            g.file = cells[1];
            t.graphs.push_back(std::move(g));
        } else if (tag == "keep" || tag == "omit") {
            u64 nodeid{};
            if (cells.size() != 2 || !parse_nodeid(cells[1], nodeid)) return bad();
            (tag == "keep" ? t.keep : t.omit).push_back(nodeid);
        } else if (tag != "key" && tag != "title" && tag != "description" && tag != "contents" && tag != "next" && tag != "mode"
                   && tag != "source" && tag != "parent" && tag != "stock_name" && tag != "lighting" && tag != "lighting_refused"
                   && tag != "warning" && tag != "shell" && tag != "ops") {
            return bad();
        }
    }
    if (t.key.empty() || t.title.empty() || t.description.empty() || t.contents.empty() || t.next.empty() || t.source.empty()
        || !has_box || !has_chart || t.keep.empty() || t.kits.empty() || !model::gameplay::mode_from_key(t.mode)) {
        return refused<MapTemplate>("TEMPLATE.INCOMPLETE", "The template '" + t.key
                                                               + "' lacks its key, title, description, contents, next step, mode, "
                                                                 "source, box, chart density, kept actors or kits.");
    }
    std::sort(t.keep.begin(), t.keep.end());
    std::sort(t.omit.begin(), t.omit.end());
    return t;
}

Result<MapTemplate> read_template(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return refused<MapTemplate>("TEMPLATE.READ", "Cannot read the map template " + echo::path_utf8(path) + ".");
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Result<MapTemplate> t = parse_template(text);
    if (t.has_value()) t.value().folder = path.parent_path();
    return t;
}

std::vector<Result<MapTemplate>> read_templates(const fs::path& folder) {
    std::vector<fs::path> files;
    std::error_code       ec;
    for (const fs::directory_entry& e : fs::directory_iterator(folder, ec)) {
        if (e.is_regular_file() && e.path().extension() == ".tsv") files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    std::vector<Result<MapTemplate>> out;
    for (const fs::path& f : files) out.push_back(read_template(f));
    return out;
}

std::vector<Result<MapTemplate>> read_starter_templates(const fs::path& templates_folder) {
    return read_templates(templates_folder / kStartersFolder);
}

namespace {
TemplatePostCreate& post_create_hook() {
    static TemplatePostCreate hook;
    return hook;
}
std::function<void()>& stale_handler() {
    static std::function<void()> handler;
    return handler;
}

// What a template refuses when it no longer matches the user's game files.
bool is_stale_code(std::string_view code) {
    return code == "TEMPLATE.STALE" || code == "TEMPLATE.OUTSIDE" || code == "TEMPLATE.MODE_REQUIRED" || code == "TEMPLATE.DONOR_CONTENT";
}

// The starter's steps, every refusal kept as a Warning: a failed step never costs the user the map.
Status run_starter_steps(EditorController& c, const MapTemplate& t) {
    Status steps;
    if (!post_create_hook()) {
        note_skipped_starter_step(c, "all its extra steps");
        steps.add({Severity::Warning, "TEMPLATE.STARTER_STEPS",
                   "The map was made from " + t.title + " without its extra steps, because this editor cannot run them.", t.key, {}});
        return steps;
    }
    for (Diagnostic d : post_create_hook()(c, t).diagnostics()) {
        if (d.severity == Severity::Blocking) d.severity = Severity::Warning;
        steps.add(std::move(d));
    }
    return steps;
}
}  // namespace

void set_template_post_create(TemplatePostCreate hook) { post_create_hook() = std::move(hook); }
namespace {
struct SkippedSteps {
    const EditorController*  controller{};
    u64                      document{};
    std::vector<std::string> steps;
} g_skipped_steps;
}  // namespace

void note_skipped_starter_step(const EditorController& c, std::string step) {
    if (skipped_starter_steps(c).empty()) g_skipped_steps = {&c, c.document_generation(), {}};
    g_skipped_steps.steps.push_back(std::move(step));
}

std::span<const std::string> skipped_starter_steps(const EditorController& c) {
    if (g_skipped_steps.controller != &c || g_skipped_steps.document != c.document_generation()) return {};
    return g_skipped_steps.steps;
}

void start_new_map_history(EditorController& c) {
    const bool skipped = !skipped_starter_steps(c).empty();
    c.start_history_here();
    if (skipped) g_skipped_steps.document = c.document_generation();
}

void set_template_stale_handler(std::function<void()> handler) { stale_handler() = std::move(handler); }
void report_template_stale() {
    if (stale_handler()) stale_handler()();
}

// `outward`: the faces look out of the box (a slab seen from above) instead of into it (a room).
model::MeshBody box_mesh(const Aabb& inside, bool outward) {
    const Vec3 half{(inside.hi.x - inside.lo.x) / 2, (inside.hi.y - inside.lo.y) / 2, (inside.hi.z - inside.lo.z) / 2};
    model::MeshBody mesh;
    struct Chart {
        u32 first, count;
        f32 w, h;
    };
    std::vector<Chart> charts;
    // One face: `normal` points into the room; u and v span it, u x v == normal keeps the winding inward.
    const auto face = [&](Vec3 centre, Vec3 u, Vec3 v, f32 u_len, f32 v_len, Vec3 normal) {
        const u32 nu = std::max(1u, static_cast<u32>(std::lround(u_len / kTile)));
        const u32 nv = std::max(1u, static_cast<u32>(std::lround(v_len / kTile)));
        const u32 base = static_cast<u32>(mesh.positions.size());
        for (u32 j = 0; j <= nv; ++j) {
            for (u32 i = 0; i <= nu; ++i) {
                const f32 s = u_len * (static_cast<f32>(i) / nu - 0.5f), r = v_len * (static_cast<f32>(j) / nv - 0.5f);
                mesh.positions.push_back({centre.x + u.x * s + v.x * r, centre.y + u.y * s + v.y * r, centre.z + u.z * s + v.z * r});
                mesh.normals.push_back(normal);
                mesh.tangents.push_back({u.x, u.y, u.z, 1.f});
                mesh.uv0.push_back({(s + u_len / 2) / kTile, (r + v_len / 2) / kTile});
                mesh.uv1_lightmap.push_back({s + u_len / 2, r + v_len / 2});
            }
        }
        charts.push_back({base, (nu + 1) * (nv + 1), u_len, v_len});
        for (u32 j = 0; j < nv; ++j) {
            for (u32 i = 0; i < nu; ++i) {
                const u32 a = base + j * (nu + 1) + i, b = a + 1, d = a + nu + 1, e = d + 1;
                for (u32 k : {a, b, d, b, e, d}) mesh.indices.push_back(k);
            }
        }
    };
    const f32 w = 2 * half.x, h = 2 * half.y, l = 2 * half.z;
    face({0, -half.y, 0}, {0, 0, 1}, {1, 0, 0}, l, w, {0, 1, 0});    // floor
    face({0, half.y, 0}, {1, 0, 0}, {0, 0, 1}, w, l, {0, -1, 0});    // ceiling
    face({-half.x, 0, 0}, {0, 1, 0}, {0, 0, 1}, h, l, {1, 0, 0});
    face({half.x, 0, 0}, {0, 0, 1}, {0, 1, 0}, l, h, {-1, 0, 0});
    face({0, 0, -half.z}, {1, 0, 0}, {0, 1, 0}, w, h, {0, 0, 1});
    face({0, 0, half.z}, {0, 1, 0}, {1, 0, 0}, h, w, {0, 0, -1});
    // Lightmap UVs: each face is one chart at one texel density, packed on shelves with a gutter.
    f32 area = 0, widest = 0;
    for (const Chart& c : charts) {
        area += c.w * c.h;
        widest = std::max({widest, c.w, c.h});
    }
    const f32 gutter = widest * 0.02f;
    const f32 shelf_width = std::max(widest, std::sqrt(area) * 1.25f) + 2 * gutter;
    f32       x = gutter, y = gutter, shelf_height = 0;
    std::vector<Vec2> origin;
    for (const Chart& c : charts) {
        if (x + c.w + gutter > shelf_width) {
            x = gutter;
            y += shelf_height + gutter;
            shelf_height = 0;
        }
        origin.push_back({x, y});
        x += c.w + gutter;
        shelf_height = std::max(shelf_height, c.h);
    }
    const f32 extent = std::max(shelf_width, y + shelf_height + gutter);
    for (std::size_t i = 0; i < charts.size(); ++i) {
        for (u32 k = charts[i].first; k < charts[i].first + charts[i].count; ++k) {
            Vec2& uv = mesh.uv1_lightmap[k];
            uv = {(origin[i].x + uv.x) / extent, (origin[i].y + uv.y) / extent};
        }
    }
    if (outward) {
        for (Vec3& n : mesh.normals) n = {-n.x, -n.y, -n.z};
        for (auto& t : mesh.tangents) t.w = -t.w;
        for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) std::swap(mesh.indices[i + 1], mesh.indices[i + 2]);
    }
    mesh.submeshes.push_back({0, static_cast<u32>(mesh.indices.size()), {}});
    return mesh;
}

namespace {

// One metre squares in two shades with a thin line around each four: a sense of distance on an empty floor.
Result<importers::ImportedTexture> floor_pattern() {
    constexpr u32 kSize = 256, kSquare = 64, kLine = 2;   // the picture covers kTile, four squares a side
    std::vector<f32> pixels;
    pixels.reserve(std::size_t{kSize} * kSize * 4);
    for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
            const bool line = x < kLine || y < kLine || x >= kSize - kLine || y >= kSize - kLine;
            const f32  shade = line ? 0.6f : (x / kSquare + y / kSquare) % 2 == 0 ? 1.f : 0.88f;
            pixels.insert(pixels.end(), {shade, shade, shade, 1.f});
        }
    }
    importers::PixelImportRequest request;
    request.width = request.height = kSize;
    request.rgba = pixels;
    request.linear = true;
    request.dxgi_format = importers::target_texture_format(codecs::Platform::Win10, codecs::InputRole::Albedo, 0);
    request.bc7_quality = codecs::BcQuality::Quick;
    Result<importers::TextureImportResult> made = importers::import_texture_pixels(request);
    if (!made.has_value()) return Result<importers::ImportedTexture>(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
    return importers::ImportedTexture{"floor/basecolor", static_cast<u64>(rad_hash("floor squares 1")), std::move(made.value().body)};
}

EditorController::ImportedMaterials floor_material() {
    EditorController::ImportedMaterials floor;
    importers::ImportedMaterial grey = importers::default_imported_material();
    grey.name = "Floor";
    grey.body.bakecolor = Vec4{kFloorGrey, kFloorGrey, kFloorGrey, 1.f};
    if (Result<importers::ImportedTexture> pattern = floor_pattern(); pattern.has_value()) {
        floor.textures.push_back(std::move(pattern.value()));
        grey.body.bindings.emplace_back().input_name = rad_hash("basecolor");
        grey.binding_textures.push_back(0);
    }
    floor.materials.push_back(std::move(grey));
    floor.part_submesh_materials = {{0}};
    return floor;
}

// The source level's sky was fitted inside its own rooms, so an open floor gets one that suits the level's look.
std::string open_floor_lighting(const model::Document& doc, std::string lighting) {
    if (const std::optional<OpenAirLight> open_air = open_air_light(doc)) {
        char      sky[160];
        const Rgb r = open_air->sky_radiance;
        std::snprintf(sky, sizeof sky, ";ambient_radiance=%.6g,%.6g,%.6g;ground_ratio=1,1,1;sun_angular_radius_deg=%g", r.r, r.g, r.b, kSunRadiusDeg);
        lighting += sky;
    }
    return lighting;
}

Vec3 fill_lamp_place() { return {kFillTowards.x * kFillDistance, kFillTowards.y * kFillDistance, kFillTowards.z * kFillDistance}; }

Status add_blank_light(EditorController& c, LightKind kind, model::LightUse use, const Trs& at, std::string name, const std::function<void(model::LightFields&)>& change) {
    Result<LightId> added = c.add_light(kind, use, at);
    if (!added.has_value()) return Status(std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end()));
    for (const model::SceneLight& light : c.document().lights) {
        if (light.id != added.value()) continue;
        model::LightFields fields = model::read_fields(light);
        change(fields);
        fields.light_mask = 0xFFFF;   // statics carry mask 1: it must reach the floor and anything imported
        fields.volumetric_fog = false;
        fields.light_shaft = false;
        if (Status set = c.set_light_fields(added.value(), fields); !set.ok()) return set;
        return light.name == name ? Status{} : c.rename_light(added.value(), std::move(name));
    }
    return refuse("TEMPLATE.SUN", "The new map's light was not added.");
}

// A true blank carries none of its source's lights: the source's sun brings its volumetric fog (light shafts and
// their dust) and its masks. It gets a new sun 50 degrees up, from the registry's sun prototype, and a weak light from
// the other side: without it the two sides of a box that face away from the sun look the same.
Status light_from_scratch(EditorController& c) {
    std::vector<LightId> stock;
    for (const model::SceneLight& light : c.document().lights) stock.push_back(light.id);
    if (!stock.empty()) {
        if (Status deleted = c.delete_lights(stock); !deleted.ok()) return deleted;
    }
    // The level's first directional light is added as its sun: kNewSunPitch below the horizon, kSunHeading from +Z towards +X.
    const f32 sp = std::sin(kNewSunPitch / 2), cp = std::cos(kNewSunPitch / 2), sh = std::sin(kSunHeading / 2), ch = std::cos(kSunHeading / 2);
    Trs at{};
    at.rot = {ch * sp, sh * cp, -sh * sp, ch * cp};
    model::LightFields sun;
    if (Status added = add_blank_light(c, LightKind::Directional, model::LightUse::Both, at, "Sun", [&](model::LightFields& f) { sun = f; }); !added.ok()) return added;
    // Only in the finished lighting: a surface takes one directional light live, so a second one would not reach it.
    Trs far_off{};
    far_off.pos = fill_lamp_place();
    return add_blank_light(c, LightKind::Point, model::LightUse::BakedOnly, far_off, kFillName, [&](model::LightFields& f) {
        f.colour_linear = sun.colour_linear;
        f.range = f.fade_range = kFillFade;
        f.atten_exponent = 1;
        // The bake still shadows it. The flag would only claim the one lamp a surface keeps a shadow for, over the maker's lamps.
        f.baked_shadow = false;
        f.intensity = kFillShare * sun.intensity / (1.f / kFillDistance - 1.f / kFillFade);
    });
}

// A required host stays, out of sight and out of reach below the floor: the mode needs it to exist, not to show.
// Its own scripts drive its drawn components, so they cannot be removed.
Status sink_required_scenery(EditorController& c, std::string_view source) {
    const std::vector<u64> required = mode_required_hosts(source);
    std::vector<ActorId>   hosts;
    for (const model::Actor& a : c.document().actors) {
        if (std::ranges::find(required, static_cast<u64>(a.nodeid)) != required.end()) hosts.push_back(a.id);
    }
    if (hosts.empty()) return {};
    c.begin_transform_preview(hosts);
    for (const ActorId root : c.preview_roots()) {
        Transform to = model::find_actor(c.document(), root)->transform;
        to.pos.y -= kOutOfSightDepth;
        c.preview_transform(root, to);
    }
    return c.commit_transform();
}

// The source's probes would reflect its own room into the blank: one probe at standing height over the floor,
// captured by the map's own bake, reflecting against the room.
// probe_crash_tests' must-fails (--mutant): ECHO_PROBECRASH_MUTANT names the fix to skip.
static bool probecrash_mutant(const char* name) {
    char*       value = nullptr;
    std::size_t size = 0;
    const bool  on = _dupenv_s(&value, &size, "ECHO_PROBECRASH_MUTANT") == 0 && value != nullptr && std::strcmp(value, name) == 0;
    std::free(value);
    return on;
}

Status probes_from_scratch(EditorController& c, const Aabb& room) {
    const Vec3 centre{(room.lo.x + room.hi.x) / 2, (room.lo.y + room.hi.y) / 2, (room.lo.z + room.hi.z) / 2};
    const Vec3 half{(room.hi.x - room.lo.x) / 2, (room.hi.y - room.lo.y) / 2, (room.hi.z - room.lo.z) / 2};
    const Vec3 eye{centre.x, std::min(room.lo.y + kProbeEyeHeight, centre.y), centre.z};
    Result<bakes::ProbeSet> set = bakes::with_probe_at({}, eye);
    if (!set.has_value()) return Status(std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end()));
    set.value().parallax.front() = Obb{centre, {}, half};
    return c.set_reflection_probes(set.value(), "New map reflections");
}

std::string joined(std::span<const std::string> lines, std::size_t most) {
    std::string out;
    for (std::size_t i = 0; i < lines.size() && i < most; ++i) out += (i == 0 ? "" : "; ") + lines[i];
    if (lines.size() > most) out += "; and " + std::to_string(lines.size() - most) + " more";
    return out;
}

}  // namespace

std::vector<std::pair<std::string, u32>> component_census(const model::Document& doc) {
    std::unordered_map<std::string, u32> counts;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& c : a.components) {
            const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
            ++counts[e != nullptr ? std::string(e->type_name) : shown_symbol(static_cast<u64>(c.system), &doc)];
        }
    }
    std::vector<std::pair<std::string, u32>> out(counts.begin(), counts.end());
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<u64> mode_required_hosts(std::string_view source) {
    std::vector<u64> hosts;
    for (const auto& [level, host] : kModeRequiredHosts) {
        if (level == source) hosts.push_back(host);
    }
    return hosts;
}

bool is_mode_required_host(u64 nodeid) {
    return std::ranges::any_of(kModeRequiredHosts, [&](const auto& entry) { return entry.second == nodeid; });
}

std::unordered_set<u64> script_parameter_targets(const model::Document& doc) {
    std::unordered_set<u64> named;
    const auto script_table = std::ranges::find(codecs::cr_emitters(), "CScriptCRWin10", &codecs::CrEmitter::type_name);
    if (script_table == codecs::cr_emitters().end()) return named;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& comp : a.components) {
            if (comp.system != script_table->system) continue;
            for (const u64 target : script_targets(comp)) named.insert(target);
        }
    }
    return named;
}

Result<std::unordered_set<u64>> script_required_actors(const fs::path& corpus, const model::Document& doc,
                                                       std::span<const kits::Kit> kits, std::string_view source) {
    using Out = Result<std::unordered_set<u64>>;
    std::unordered_set<u64> required = script_parameter_targets(doc);
    Result<std::unordered_map<u64, u64>> names = script_actor_names(doc);
    if (!names.has_value()) return Out(std::vector<Diagnostic>(names.diagnostics().begin(), names.diagnostics().end()));
    std::unordered_set<u64> goals;
    for (const kits::Kit& kit : kits) {
        if (kit.source != source) continue;
        for (const kits::Member& m : kit.members) {
            if (kits::root_role(m.why) == kits::Role::Goal) goals.insert(m.nodeid);
        }
    }
    for (const u64 goal : goals) names.value().emplace(goal, goal);
    const std::vector<u64> assets = script::script_assets(doc);
    Result<ScriptTargets> named = dll_targets_by_name(corpus, names.value(), assets);
    if (!named.has_value()) return Out(std::vector<Diagnostic>(named.diagnostics().begin(), named.diagnostics().end()));
    std::unordered_set<u64> names_a_goal;
    for (const auto& [asset, targets] : named.value()) {
        for (const u64 target : targets) {
            if (goals.contains(target)) names_a_goal.insert(asset);
            else required.insert(target);
        }
    }
    std::unordered_map<u32, u64> nodeid_of;
    for (const model::Actor& a : doc.actors) nodeid_of.emplace(static_cast<u32>(a.id), static_cast<u64>(a.nodeid));
    for (const persist::ScriptRow& row : persist::script_rows(doc)) {
        if (!row.on || !names_a_goal.contains(row.asset)) continue;
        if (const auto host = nodeid_of.find(static_cast<u32>(row.actor)); host != nodeid_of.end()) required.insert(host->second);
    }
    return Out(std::move(required));
}

Result<std::vector<ScriptTargetMiss>> script_target_misses(const fs::path& corpus, const model::Document& source, const model::Document& made) {
    ScriptTargetCache cache;
    return script_target_misses(corpus, source, made, cache);
}

Result<std::vector<ScriptTargetMiss>> script_target_misses(const fs::path& corpus, const model::Document& source, const model::Document& made,
                                                           ScriptTargetCache& cache) {
    using Out = Result<std::vector<ScriptTargetMiss>>;
    using DllNames = ScriptTargetCache::DllNames;
    std::vector<ScriptTargetMiss> misses;
    const auto script_table = std::ranges::find(codecs::cr_emitters(), "CScriptCRWin10", &codecs::CrEmitter::type_name);
    if (script_table == codecs::cr_emitters().end()) return Out(std::move(misses));
    if (!cache.actor_of) {
        Result<std::unordered_map<u64, u64>> names = script_actor_names(source);
        if (!names.has_value()) return Out(std::vector<Diagnostic>(names.diagnostics().begin(), names.diagnostics().end()));
        cache.actor_of = std::move(names.value());
        for (const model::Actor& a : source.actors) {
            for (const model::ComponentInstance& comp : a.components) cache.component_names.insert(static_cast<u64>(comp.instance_name));
        }
    }
    const std::unordered_map<u64, u64>& actor_of = *cache.actor_of;
    const std::unordered_set<u64>& component_names = cache.component_names;
    std::unordered_map<u64, const model::Actor*> source_by_nodeid, made_by_nodeid;
    std::unordered_map<u32, const model::Actor*> made_by_id;
    source_by_nodeid.reserve(source.actors.size());
    made_by_nodeid.reserve(made.actors.size());
    made_by_id.reserve(made.actors.size());
    for (const model::Actor& a : source.actors) source_by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);
    for (const model::Actor& a : made.actors) {
        made_by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);
        made_by_id.emplace(static_cast<u32>(a.id), &a);
    }
    std::unordered_map<u64, DllNames>& dlls = cache.dlls;
    const auto names_of = [&](u64 asset) -> Result<const DllNames*> {
        if (const auto known = dlls.find(asset); known != dlls.end()) return Result<const DllNames*>(&known->second);
        Result<std::optional<std::vector<u8>>> dll = script::stock_script_dll(corpus, asset);
        if (!dll.has_value()) return Result<const DllNames*>(std::vector<Diagnostic>(dll.diagnostics().begin(), dll.diagnostics().end()));
        DllNames& out = dlls[asset];
        if (dll.value()) {
            const std::vector<u8>& bytes = *dll.value();
            for (std::size_t i = 0; i + sizeof(u64) <= bytes.size(); ++i) {
                u64 word;
                std::memcpy(&word, bytes.data() + i, sizeof word);
                if (const auto r = actor_of.find(word); r != actor_of.end()) out.actors.push_back(r->second);
                if (component_names.contains(word)) out.components.insert(word);
            }
        }
        return Result<const DllNames*>(&out);
    };
    std::set<std::tuple<u64, u64, u64, u64>> seen;
    const auto miss = [&](ScriptTargetMiss m) {
        if (seen.emplace(m.host, m.asset, m.actor, static_cast<u64>(m.component)).second) misses.push_back(m);
    };
    for (const persist::ScriptRow& row : persist::script_rows(made)) {
        if (!row.on) continue;
        const auto host = made_by_id.find(static_cast<u32>(row.actor));
        if (host == made_by_id.end()) continue;
        const u64 host_nodeid = static_cast<u64>(host->second->nodeid);
        Result<const DllNames*> dll = names_of(row.asset);
        if (!dll.has_value()) return Out(std::vector<Diagnostic>(dll.diagnostics().begin(), dll.diagnostics().end()));
        const DllNames& named_by_dll = *dll.value();
        std::unordered_set<u64> targets{host_nodeid};
        for (const model::ComponentInstance& comp : host->second->components) {
            if (comp.system != script_table->system || comp.instance_name != row.instance) continue;
            for (const u64 named : script_targets(comp)) {
                if (const auto r = actor_of.find(named); r != actor_of.end()) targets.insert(r->second);
            }
        }
        targets.insert(named_by_dll.actors.begin(), named_by_dll.actors.end());
        for (const u64 target : targets) {
            const auto inherited = source_by_nodeid.find(target);
            if (inherited == source_by_nodeid.end()) continue;   // the map's own actor, not the source's
            const auto kept = made_by_nodeid.find(target);
            if (kept == made_by_nodeid.end()) {
                miss({host_nodeid, row.asset, target, Symbol64{}});
                continue;
            }
            for (const model::ComponentInstance& comp : inherited->second->components) {
                if (!named_by_dll.components.contains(static_cast<u64>(comp.instance_name))) continue;
                const bool present = std::ranges::any_of(kept->second->components, [&](const model::ComponentInstance& c) {
                    return c.instance_name == comp.instance_name;
                });
                if (!present) miss({host_nodeid, row.asset, target, comp.instance_name});
            }
        }
    }
    return Out(std::move(misses));
}

std::vector<u64> mode_required_missing(const model::Document& doc, std::string_view source) {
    std::vector<u64> missing;
    for (const u64 host : mode_required_hosts(source)) {
        if (std::ranges::none_of(doc.actors, [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == host; })) {
            missing.push_back(host);
        }
    }
    return missing;
}

Result<std::vector<u64>> sublevel_streaming_scripts(const fs::path& corpus, const model::Document& doc, std::string_view source) {
    std::vector<u64>               streaming;
    const std::vector<std::string> sublevels = dist::stock_level_companions(source);
    std::unordered_set<u64>        read;
    for (const persist::ScriptRow& row : persist::script_rows(doc)) {
        if (sublevels.empty()) break;
        if (!row.on || !read.insert(row.asset).second) continue;
        const Result<std::optional<std::vector<u8>>> dll = script::stock_script_dll(corpus, row.asset);
        if (!dll.has_value()) return Result<std::vector<u64>>(std::vector<Diagnostic>(dll.diagnostics().begin(), dll.diagnostics().end()));
        if (!dll.value()) continue;
        const bool names_sublevel = std::ranges::any_of(sublevels, [&](const std::string& sub) {
            return script_names_level(*dll.value(), static_cast<u64>(rad_hash(sub)));
        });
        if (names_sublevel) streaming.push_back(row.asset);
    }
    return Result<std::vector<u64>>(std::move(streaming));
}

std::vector<std::string> donor_content(const model::Document& doc, std::span<const u64> from_source, std::span<const kits::Kit> kits,
                                       const fs::path& corpus, std::string_view source) {
    std::vector<std::string> found;
    const persist::KitMembership members = persist::kit_membership(doc, kits);
    Result<std::unordered_set<u64>> required = script_required_actors(corpus, doc, kits, source);
    if (!required.has_value()) {
        found.push_back("the scripts' DLLs do not read, so what they need cannot be told from scenery");
        return found;
    }
    const std::unordered_set<u64>& script_named = required.value();
    for (const std::string& key : members.unresolved) found.push_back("kit instance " + key + " names no kit, so its pieces cannot be told from the source's");
    for (const model::Actor& a : doc.actors) {
        const u64 nodeid = static_cast<u64>(a.nodeid);
        if (std::ranges::find(from_source, nodeid) == from_source.end()) {
            // The template's own floor or room, named "<level>/blank_floor" by the import.
            const bool own_shell = std::string_view(a.name).ends_with(kFloorName) || std::string_view(a.name).ends_with(kRoomName);
            if (!members.nodeids.contains(nodeid) && !own_shell) {
                found.push_back(shown_symbol(nodeid, &doc) + " is neither kept from the source nor a kit's piece");
            }
            continue;
        }
        if (is_mode_required_host(nodeid)) continue;   // kept out of sight (sink_required_scenery)
        if (script_named.contains(nodeid)) continue;   // a kept script needs it as it runs (kept_nodeids)
        if (const std::optional<std::string_view> type = carried_type(a, kDonorVisibleTypes)) {
            found.push_back(shown_symbol(static_cast<u64>(a.nodeid), &doc) + " carries " + std::string(*type));
        }
    }
    const auto& lights = doc.lights;
    if (lights.size() != 2 || !model::read_fields(lights.front()).sun || lights.back().name != kFillName) {
        found.push_back(std::to_string(lights.size()) + " light(s), not just the new sun and its fill light");
    }
    for (const model::SceneLight& light : lights) {
        const model::LightFields fields = model::read_fields(light);
        if (fields.volumetric_fog) found.push_back("a light with runtime volumetric fog");
        if (fields.light_shaft) found.push_back("a light with a runtime light shaft");
    }
    const Result<codecs::SceneResource> scene = codecs::stored_scene_resource(doc);
    if (!scene.has_value()) {
        found.push_back("a stored scene that does not decode");
    } else if (const std::size_t volumes = scene.value().volumes_56.size(); volumes != 0) {
        found.push_back(std::to_string(volumes) + " volumetric light volume(s): light shafts and glow");
    }
    if (bakes::document_probe_set(doc) == nullptr) found.push_back("no reflection probes of its own, so the source's ship");
    return found;
}

namespace {
constexpr u64 kCombatRules = 0x6FA8CC9CD721A563ull;
// The capture point's and the payload's round scripts: they name a winner when the time is up.
constexpr std::array<u64, 2> kObjectiveRounds{0xB7D10BCFFCB2A780ull, 0x45E8DF51B7524E20ull};
// evt_cbt_round_time_expired and nevt_to_all_round_time_expired: all that the combat rules do at 0:00.
constexpr std::array<u64, 2> kTimeUpEvents{0x731FEC95D374BFA8ull, 0xFF20BEF70EE3749Cull};
// nevt_cbt_win_blue, _win_orange, _game_win_blue, _game_win_orange
constexpr std::array<u64, 4> kWinEvents{0x321E65DA74515D6Full, 0x83EE1817FCD8BBB9ull, 0x72DEB4A77E837F5Full, 0x5543743E603A6665ull};

bool hears_time_up(const script::AuthoredGraph& graph) {
    return std::ranges::any_of(graph.nodes, [](const script::GraphNode& n) {
        const auto event = n.literals.find("event");
        return n.type == "OnEvent" && event != n.literals.end() && std::ranges::find(kTimeUpEvents, event->second.bits) != kTimeUpEvents.end();
    });
}

Status attach_graph(EditorController& c, ActorId host, const std::string& name, script::AuthoredGraph graph) {
    const std::string instance = graph.instance;
    c.session().graphs()->set(name, std::make_shared<const script::AuthoredGraph>(std::move(graph)));
    auto made = script::ScriptAttachCommand::make(c.document(), host, script::ScriptAttachCommand::Direction::Attach,
                                                  c.session().map_name(), name, instance);
    if (!made.has_value()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
    return c.submit_command({std::move(made.value()), persist::JournaledCommand{"script.attach", {}}}, "Attach " + name);
}
}  // namespace

bool is_combat_objective(u64 script) { return std::ranges::find(kObjectiveRounds, script) != kObjectiveRounds.end(); }

static bool names_winner(const script::AuthoredGraph& graph) {
    return std::ranges::any_of(graph.nodes, [](const script::GraphNode& n) {
        return n.type.find("SendEvent") != std::string::npos && std::ranges::any_of(n.literals, [](const auto& pin) {
            return std::ranges::find(kWinEvents, pin.second.bits) != kWinEvents.end();
        });
    });
}

bool names_winner_at_time_up(const script::AuthoredGraph& graph) { return hears_time_up(graph) && names_winner(graph); }

bool nothing_ends_combat_round(const model::Document& doc, const script::GraphStore& graphs, std::string_view map_name) {
    bool rules = false;
    for (const script::Attached& a : script::attached_scripts(doc, graphs, map_name)) {
        rules |= a.asset == kCombatRules;
        if (is_combat_objective(a.asset)) return false;
        const std::shared_ptr<const script::AuthoredGraph> graph = a.graph ? graphs.get(*a.graph) : nullptr;
        if (graph && hears_time_up(*graph)) return false;
    }
    return rules;
}

// The set whose objective the map still holds.
static std::optional<kits::Kit> objective_kit_of(const EditorController& c) {
    if (c.validation().mode_evidence().objectives == 0) return std::nullopt;
    const auto placed = std::ranges::find_if(c.document().level.kits, [](const model::KitInstance& k) { return !submode_of_kit(k.key).empty(); });
    if (placed == c.document().level.kits.end()) return std::nullopt;
    for (Result<kits::Kit>& kit : kits::read_kits(EditorController::kits_directory()))
        if (kit.has_value() && kit.value().key == placed->key) return std::move(kit.value());
    return std::nullopt;
}

// The round script sits on the match's host, so it goes when that is deleted, and the Combat match set lacks it.
static Status restore_objective_round(EditorController& c, kits::Kit kit) {
    std::erase_if(kit.scripts, [](const kits::Script& s) { return !is_combat_objective(s.asset); });
    if (kit.scripts.empty()) return refuse("KIT.ROUND_SCRIPT", "The objective's set brings no script that names the winner.");
    const u64 host = kit.scripts.front().host;
    std::erase_if(kit.members, [&](const kits::Member& m) { return m.nodeid != host; });
    std::erase_if(kit.aliases, [&](const auto& alias) { return alias.second != host; });
    std::erase_if(kit.scene_rows, [&](u64 owner) { return owner != host; });
    kit.balance_owners.clear();
    kit.root_shapes.clear();
    kit.requires_kits.clear();
    Result<persist::KitData> data = persist::read_kit_data(EditorController::kits_directory());
    if (!data.has_value()) return Status(std::vector<Diagnostic>(data.diagnostics().begin(), data.diagnostics().end()));
    return c.add_kit(kit, data.value(), kit.anchor, persist::KitFill::MissingOnly);
}

static Status give_round_script(EditorController& c) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (!store || !nothing_ends_combat_round(c.document(), *store, c.session().map_name())) return {};
    if (std::optional<kits::Kit> objective = objective_kit_of(c)) return restore_objective_round(c, std::move(*objective));
    const TemplateGraphRecipe& recipe = kDeathmatchGraphs.front();
    const auto host = std::ranges::find(c.document().actors, recipe.host, [](const model::Actor& a) { return static_cast<u64>(a.nodeid); });
    if (host == c.document().actors.end()) return {};
    std::ifstream in(executable_dir() / "templates" / "graphs" / recipe.file, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    Result<script::AuthoredGraph> graph = script::parse_graph(text);
    if (text.empty() || !graph.has_value()) {
        return refuse("TEMPLATE.GRAPH", "The script that ends a combat round is missing or does not read, so nothing ends the match at 0:00. Reinstall the editor's data.");
    }
    const std::string name = echo::path_utf8(fs::path(recipe.file).stem());
    const Symbol64    slot = script::graph_component_name(name, graph.value());
    const std::vector<script::Attached> attached = script::attached_scripts(c.document(), *store, c.session().map_name());
    const auto holder = std::ranges::find_if(attached, [&](const script::Attached& a) { return a.actor == host->id && a.instance == slot; });
    if (holder == attached.end()) return attach_graph(c, host->id, name, std::move(graph.value()));
    // A blank made before the script could end a round has its two empty calls there. Anything else is the maker's own.
    const std::shared_ptr<const script::AuthoredGraph> held = holder->graph ? store->get(*holder->graph) : nullptr;
    if (held && *holder->graph == name && std::ranges::all_of(held->nodes, [](const script::GraphNode& n) { return n.type == "FunctionEntry"; }))
        store->set(name, std::make_shared<const script::AuthoredGraph>(std::move(graph.value())));
    return {};
}

Status complete_combat_round(EditorController& c) {
    Status ends = give_round_script(c);
    if (!ends.ok()) return ends;
    for (const Diagnostic& d : limit_clock_round(c).diagnostics()) ends.add(d);
    return ends;
}

bool clock_decides_round(const EditorController& c) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const model::mode::ModeSpec&               mode = c.session().mode_spec();
    if (!store || mode.kind == model::mode::ModeKind::Custom || !mode.combat_mode.empty() || !combat_submode(c.document()).empty()) return false;
    bool rules = false, by_clock = false;
    for (const script::Attached& a : script::attached_scripts(c.document(), *store, c.session().map_name())) {
        rules |= a.asset == kCombatRules;
        if (is_combat_objective(a.asset)) return false;
        const std::shared_ptr<const script::AuthoredGraph> graph = a.graph ? store->get(*a.graph) : nullptr;
        if (!graph || !names_winner(*graph)) continue;
        if (!hears_time_up(*graph)) return false;
        by_clock = true;
    }
    return rules && by_clock;
}

namespace {
const model::rules::EditKey kTimeLimit{model::rules::File::MapSettings, "round_timers|start"};
// The Time limit field never writes a number this way, so a limit the maker typed is told from the editor's.
constexpr std::string_view kEditorLimit = "600.00";
}  // namespace

std::optional<double> unlimited_clock_round(const EditorController& c) {
    if (!clock_decides_round(c)) return std::nullopt;
    const Result<StockRules> stock = stock_rules(read_balance_list(c.document()), c.session().corpus(), c.session().settings().level_name);
    const StockRulesFile*    file = stock.has_value() ? stock.value().file(kTimeLimit.first) : nullptr;
    if (file == nullptr || c.session().file_edits().contains(file->hash)) return std::nullopt;
    const Result<std::vector<RuleRow>> rows = rule_rows(*file, c.session().rule_edits());
    if (!rows.has_value()) return std::nullopt;
    const auto limit = std::ranges::find(rows.value(), kTimeLimit.second, &RuleRow::path);
    if (limit == rows.value().end() || limit->number != limit->field->untimed) return std::nullopt;
    return limit->number;
}

Status limit_clock_round(EditorController& c) {
    if (!unlimited_clock_round(c)) return {};
    model::mode::ModeSpec mode = c.session().mode_spec();
    model::rules::Edits   rules = c.session().rule_edits();
    rules[kTimeLimit] = kEditorLimit;
    if (mode.kind == model::mode::ModeKind::Stock) {   // which exports no changed rules
        mode.kind = model::mode::ModeKind::Modified;
        gamemode::heal_mode_identity(mode, c.session().settings().level_name);
    }
    return c.set_mode(std::move(mode), std::move(rules), "Set the time limit to 10 minutes");
}

bool take_back_editor_limit(model::mode::ModeSpec& mode, model::rules::Edits& rules, std::string_view level_name) {
    const auto limit = rules.find(kTimeLimit);
    if (limit == rules.end() || limit->second != kEditorLimit) return false;
    rules.erase(limit);
    if (!rules.empty() || mode.kind != model::mode::ModeKind::Modified) return true;
    model::mode::ModeSpec stock = mode;
    stock.kind = model::mode::ModeKind::Stock;
    stock.name.clear();
    model::mode::ModeSpec named = stock;
    named.kind = model::mode::ModeKind::Modified;
    gamemode::heal_mode_identity(named, level_name);
    if (named == mode) mode = std::move(stock);
    return true;
}

std::optional<std::pair<std::string_view, std::string>> blank_it_was_made_from(const model::Document& doc, std::string_view source) {
    const Vec3 fill = fill_lamp_place();
    const bool has_fill = std::ranges::any_of(doc.lights, [&](const model::SceneLight& light) {
        return model::use_of(light) == model::LightUse::BakedOnly && model::read_fields(light).kind == LightKind::Point && light.pose.pos.x == fill.x
               && light.pose.pos.y == fill.y && light.pose.pos.z == fill.z;
    });
    if (!doc.level.own_post_effects || !has_fill) return std::nullopt;
    const std::span<const TemplateRecipe> recipes = template_recipes();
    const auto from = std::ranges::find_if(recipes, [&](const TemplateRecipe& r) { return r.core_shell && r.source == source; });
    if (from == recipes.end()) return std::nullopt;
    return std::pair{from->key, open_floor_lighting(doc, std::string(from->lighting))};
}

static Status attach_template_graphs(EditorController& c, const MapTemplate& t) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (!t.graphs.empty() && !store) return refuse("TEMPLATE.GRAPH", "The new map has no graph store for the template's scripts.");
    for (const TemplateGraph& tg : t.graphs) {
        // Templates made on this PC lie in the settings folder; their scripts come with the program.
        std::error_code ec;
        fs::path        file = t.folder / "graphs" / tg.file;
        if (!fs::exists(file, ec)) file = executable_dir() / "templates" / "graphs" / tg.file;
        std::ifstream in(file, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        Result<script::AuthoredGraph> graph = script::parse_graph(text);
        if (text.empty() || !graph.has_value()) {
            return refuse("TEMPLATE.GRAPH", "The template '" + t.title + "' names the script graph " + tg.file + ", which "
                                                + (text.empty() ? "is missing" : "does not read") + ". Reinstall the editor's data.");
        }
        const model::Actor* host = nullptr;
        for (const model::Actor& a : c.document().actors) {
            if (static_cast<u64>(a.nodeid) == tg.host) host = &a;
        }
        if (host == nullptr) {
            return refuse("TEMPLATE.GRAPH", "The template '" + t.title + "' attaches " + tg.file + " to " + shown_symbol(tg.host)
                                                + ", which the map does not hold. " + std::string(echo::kits::stale_template_advice()));
        }
        if (Status s = attach_graph(c, host->id, echo::path_utf8(fs::path(tg.file).stem()), std::move(graph.value())); !s.ok()) return s;
    }
    return {};
}

Status create_from_template(EditorController& c, const fs::path& corpus, const MapTemplate& t, std::string_view map_name,
                            std::string_view parent, bool strip_inherited_sound) {
    EditorSession& session = c.session();
    const fs::path level_values = session.solved_lighting_dir();
    session.set_solved_lighting_dir(solved_lighting_dir_for_template(level_values, t.source));
    Status status = c.open_stock_level(corpus, t.source, t.omit);
    session.set_solved_lighting_dir(level_values);
    if (!status.ok()) return status;
    session.set_map_name(std::string(map_name));
    session.set_rules_preset(t.mode);
    session.set_parent_level(parent);

    std::vector<ActorId>    scenery;
    std::unordered_set<u64> present;
    for (const model::Actor& a : c.document().actors) {
        const u64 nodeid = static_cast<u64>(a.nodeid);
        present.insert(nodeid);
        if (!std::binary_search(t.keep.begin(), t.keep.end(), nodeid)) scenery.push_back(a.id);
    }
    const std::size_t missing = static_cast<std::size_t>(
        std::count_if(t.keep.begin(), t.keep.end(), [&](u64 nodeid) { return !present.contains(nodeid); }));
    if (missing != 0) {
        c.close();
        report_template_stale();
        return refuse("TEMPLATE.STALE", "The template '" + t.title + "' names " + std::to_string(missing) + " object(s) that "
                                            + t.source + " in your game files does not have. " + std::string(kRebuilding));
    }
    const auto fail = [&](Status why) {
        c.close();
        const auto& found = why.diagnostics();
        if (std::any_of(found.begin(), found.end(), [](const Diagnostic& d) { return is_stale_code(d.code); })) report_template_stale();
        return why;
    };
    // The room goes in first: deleting the scenery removes the level's last static model, and with it
    // the component system a model needs.
    // A true blank stands on an open floor: a slab whose top is the room's floor, reaching past its walls.
    const bool core = t.shell == "core";
    const Aabb room = core ? Aabb{{t.box.lo.x - kFloorMargin, t.box.lo.y - kFloorThickness, t.box.lo.z - kFloorMargin},
                                  {t.box.hi.x + kFloorMargin, t.box.lo.y, t.box.hi.z + kFloorMargin}}
                           : t.box;
    const Vec3 centre{(room.lo.x + room.hi.x) / 2, (room.lo.y + room.hi.y) / 2, (room.lo.z + room.hi.z) / 2};
    const Aabb local{{room.lo.x - centre.x, room.lo.y - centre.y, room.lo.z - centre.z},
                     {room.hi.x - centre.x, room.hi.y - centre.y, room.hi.z - centre.z}};
    Transform room_at{};
    room_at.pos = centre;
    if (Status placed = c.place_imported_model(std::string(core ? kFloorName : kRoomName), {box_mesh(room, core)},
                                               std::span<const Aabb>(&local, 1), room_at,
                                               core ? floor_material() : EditorController::ImportedMaterials{});
        !placed.ok()) {
        return fail(placed);
    }
    // Plain Delete, guards and all: the level opened without the pieces the kits supply, so what is left
    // outside the shell is scenery.
    if (!scenery.empty()) {
        c.select(scenery, SelectMode::Replace);
        if (Status deleted = c.delete_selected(); !deleted.ok()) return fail(deleted);
    }
    if (strip_inherited_sound) {
        // A stock level holds no kit instances, so every row left after the scenery delete is the source's. The
        // shell keeps every script host, and its scripts play their host's sounds.
        for (const persist::InheritedSound which : {persist::InheritedSound::Emitters, persist::InheritedSound::Ambient}) {
            if (persist::sound_rows(c.document(), persist::kit_membership(c.document(), {}), which, c.sound_owners(), true).inherited.empty()) {
                continue;
            }
            if (Status stripped = c.remove_inherited_sound(which, {}, true); !stripped.ok()) return fail(stripped);
        }
    }
    if (Status removed = session.remove_stock_world(); !removed.ok()) return fail(removed);
    // Without it the game shows the level's look only once a player's body changes (launch tubes, chassis zones), so
    // adding the first tube would change the whole map's brightness. The new lights are made for this look.
    persist::LevelSettings shown = session.level_settings();
    shown.facts.own_post_effects = true;
    if (!session.set_level_settings(shown, "New map's look")) return fail(refuse("TEMPLATE.LOOK", "The new map could not take its level's look."));
    if (core) {
        if (Status lit = light_from_scratch(c); !lit.ok()) return fail(lit);
        if (Status cleared = c.clear_volumetric_light_volumes("New map: no light volumes"); !cleared.ok()) return fail(cleared);
        if (Status cleared = c.clear_sound_zones("New map: no sound zones"); !cleared.ok()) return fail(cleared);
        if (Status cleared = c.clear_level_shapes("New map: no level shapes"); !cleared.ok()) return fail(cleared);
        if (Status sunk = sink_required_scenery(c, t.source); !sunk.ok()) return fail(sunk);
    }
    // Every blank, core or not: the source's probes would reflect the world just removed.
    if (!probecrash_mutant("donor_probes")) {
        if (Status probes = probes_from_scratch(c, t.box); !probes.ok()) return fail(probes);
    }
    // After the world removal, so it cannot touch what a kit brings.
    for (const TemplateKit& k : t.kits) {
        Status added = c.add_kit(k.key, k.at, persist::KitFill::All);
        if (!added.ok()) return fail(added);
    }
    // The shell's scripts name a Mint member by its stock nodeid; the kit brought it under a new one.
    std::vector<std::string> kit_keys;
    for (const TemplateKit& k : t.kits) kit_keys.push_back(k.key);
    if (Status followed = c.follow_minted_members(kit_keys); !followed.ok()) return fail(followed);
    if (Status placed = place_entries(c, t.entries); !placed.ok()) return fail(placed);
    if (Status attached = attach_template_graphs(c, t); !attached.ok()) return fail(attached);
    c.clear_selection();
    if (const std::vector<ActorId> out = outside_room(c.document(), *model::gameplay::mode_from_key(t.mode), t.box); !out.empty()) {
        return fail(refuse("TEMPLATE.OUTSIDE", std::to_string(out.size()) + " spawn point(s) or objective(s) of the template '" + t.title
                                                   + "' lie outside its room. " + std::string(kRebuilding)));
    }
    if (Status recorded = session.record_chart_density(t.chart); !recorded.ok()) return fail(recorded);
    if (Status lit = session.adopt_template_lighting(t.key, core ? open_floor_lighting(c.document(), t.lighting) : t.lighting); !lit.ok()) return fail(lit);
    if (core) {
        if (const std::vector<u64> absent = mode_required_missing(c.document(), t.source); !absent.empty()) {
            return fail(refuse("TEMPLATE.MODE_REQUIRED", "The true blank '" + t.title + "' lacks " + std::to_string(absent.size())
                                                           + " of the game objects its mode needs to load. " + std::string(kRebuilding)));
        }
        std::vector<kits::Kit> library;
        for (Result<kits::Kit>& k : kits::read_kits(EditorController::kits_directory())) {
            if (k.has_value()) library.push_back(std::move(k.value()));
        }
        if (const std::vector<std::string> donor = donor_content(c.document(), t.keep, library, corpus, t.source); !donor.empty()) {
            return fail(refuse("TEMPLATE.DONOR_CONTENT", "The true blank '" + t.title + "' still holds " + std::to_string(donor.size())
                                                             + " piece(s) of " + t.source + "'s scenery: " + joined(donor, 5)
                                                             + ". " + std::string(kRebuilding)));
        }
    }
    // Before the history starts, so Undo cannot strip what the starter added.
    Status steps;
    if (!t.ops.empty() && g_starter_mutant != StarterMutant::OpsUndoable) steps = run_starter_steps(c, t);
    if (g_starter_mutant == StarterMutant::RefuseOnStep && !steps.diagnostics().empty()) return fail(steps);
    start_new_map_history(c);
    if (!t.ops.empty() && g_starter_mutant == StarterMutant::OpsUndoable) steps = run_starter_steps(c, t);
    for (const Diagnostic& d : steps.diagnostics()) status.add(d);
    return status;
}

}  // namespace echo::ui
