#include <echo/document-model/validate.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/work_counters.hpp>

#include <echo/document-model/doc_index.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/document-model/physics_tunables.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <array>
#include <cctype>
#include <map>
#include <set>
#include <unordered_set>

namespace echo::model {
namespace detail {
// mode6_tests' --mode6-mutant primary-unoffered: an arena map with no primary offers Add spawn points again.
bool g_primary_fix_unoffered = false;
}  // namespace detail

namespace {

// Every actor-table parent link and every per-system row index is a u16 whose 0xFFFF means "none".
constexpr std::size_t kU16Ceiling = 0xFFFF;

constexpr u32 kUnsetU16 = 0xFFFF;
constexpr u32 kPrimarySpawnId = model::gameplay::kUnsetId;
constexpr std::array<u32, 2> kProtectedSpawnIds = {10000, 10100};   // arena_a; meaning undecoded (A16)

// A16: arena and combat need at least the stock count, social at least one spawn. The census
// (validate_tests prints it): mpl_arena_a has 5 blue and 5 orange team slots besides the protected
// 10000/10100 pair; mpl_combat_dyson has 5 spawns, all in the 200 block, and no Primary.
constexpr u32 kArenaTeamMinimum = 5;
constexpr u32 kCombatSpawnMinimum = 5;
constexpr std::string_view kRootLevel = "r14_glb_global_root";   // the top of the game's level tree

constexpr std::string_view kMultiplayerParent = "r14_glb_global_mp";
constexpr std::size_t kMaxSelectedActors = 64;

CsNameHash system_of(std::string_view type_name) {
    return static_cast<CsNameHash>(static_cast<u64>(rad_hash(type_name)));
}

FieldRef resolve(std::string_view type_name, std::string_view field_name) {
    Result<FieldRef> ref = FieldAccess::resolve(system_of(type_name), field_name);
    return ref.has_value() ? ref.value() : FieldRef{};
}

std::optional<u32> u32_field(const ComponentInstance& comp, FieldRef ref) {
    const FieldValue* value = FieldAccess::read(comp, ref);
    const u32* v = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
    return v != nullptr ? std::optional<u32>(*v) : std::nullopt;
}

// L-13: an instance model resolves these siblings on its own actor; a missing one fails the load.
struct SiblingRule {
    CsNameHash                    owner;
    std::string_view              owner_label;
    std::vector<CsNameHash>       required;
    std::vector<std::string_view> required_labels;
};

const std::vector<SiblingRule>& sibling_rules() {
    static const std::vector<SiblingRule> rules = [] {
        const std::array<std::string_view, 4> types = {"CTransformCRWin10", "CFrustumCullCRWin10",
                                                       "COcclusionCullCRWin10", "CLevelAABBCRWin10"};
        const std::array<std::string_view, 4> labels = {"transform", "frustum culling",
                                                        "occlusion culling", "level bounds"};
        SiblingRule base{system_of("CInstanceModelCRWin10"), "model", {}, {}};
        SiblingRule stat{system_of("CStaticInstanceModelCRWin10"), "static model", {}, {}};
        for (std::size_t i = 0; i < types.size(); ++i) {
            if (i < 3) {
                base.required.push_back(system_of(types[i]));
                base.required_labels.push_back(labels[i]);
            }
            stat.required.push_back(system_of(types[i]));
            stat.required_labels.push_back(labels[i]);
        }
        // button_census.tsv: all 1479 stock CR15ButtonInteractCR actors carry a transform
        SiblingRule button{system_of("CR15ButtonInteractCRWin10"), "button", {system_of("CTransformCRWin10")}, {"transform"}};
        return std::vector<SiblingRule>{base, stat, button};
    }();
    return rules;
}

NestedFieldRef nested_or_null(CsNameHash system, std::string_view table, std::string_view field) {
    Result<NestedFieldRef> ref = NestedAccess::resolve(system, table, field);
    return ref.has_value() ? ref.value() : NestedFieldRef{};
}

std::optional<u64> held_u64(const FieldValue* value) {
    if (value == nullptr) return std::nullopt;
    if (const auto* sym = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value->v)) return *raw;
    return std::nullopt;
}

std::string_view reference_role(std::string_view field) {
    static constexpr std::pair<std::string_view, std::string_view> kRoles[] = {
        {"homebaseactor.nodeid", "home base"},
        {"lefttriggeractor.nodeid", "left trigger"},
        {"righttriggeractor.nodeid", "right trigger"},
    };
    for (const auto& [raw, words] : kRoles) {
        if (field == raw) return words;
    }
    return {};
}

SpawnTeam team_of_spawn(u32 id, bool primary) {
    if (primary) return SpawnTeam::Primary;
    if (std::find(kProtectedSpawnIds.begin(), kProtectedSpawnIds.end(), id) != kProtectedSpawnIds.end()) {
        return SpawnTeam::Protected;
    }
    // Spawn-id law: id = slot + 100 * series, slot < 16 (BUILD_AND_PLAY.md s4). The series are the
    // ones the 32 stock levels use: 0-4 in arenas and war_room, 200-211 in arenas and combat maps,
    // 300-314 and 400 in the two social lobbies.
    if (id % 100 >= 16) return SpawnTeam::Unknown;
    switch (id / 100) {
        case 0: return SpawnTeam::Blue;
        case 1: return SpawnTeam::Orange;
        case 2: return SpawnTeam::Spectator;
        case 3: return SpawnTeam::Social;
        case 4: return SpawnTeam::Social4;
        default: return SpawnTeam::Unknown;
    }
}

const char* team_name(SpawnTeam team) {
    switch (team) {
        case SpawnTeam::Blue: return "blue team";
        case SpawnTeam::Orange: return "orange team";
        case SpawnTeam::Spectator: return "spectators";
        case SpawnTeam::Social: return "social players";
        default: return "players";
    }
}

const char* mode_name(LevelMode mode) {
    switch (mode) {
        case LevelMode::Arena: return "arena";
        case LevelMode::Combat: return "combat";
        case LevelMode::Social: return "social";
    }
    return "social";
}

std::string plural(std::size_t n, std::string_view one, std::string_view many) {
    return std::to_string(n) + " " + std::string(n == 1 ? one : many);
}

ValidationIssue make_issue(Severity severity, std::string code, std::string message, std::string fix,
                           std::vector<ActorId> actors = {}, std::vector<std::string> details = {}) {
    if (actors.size() > kMaxSelectedActors) actors.resize(kMaxSelectedActors);
    if (!message.empty()) message[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(message[0])));
    return {severity, std::move(code), std::move(message), std::move(fix), std::move(actors), std::move(details)};
}

std::string quoted_label(const Actor& actor, const ValidationContext& ctx) {
    std::string name = ctx.label ? ctx.label(actor) : persistence::shown_actor_name(actor.name);
    if (name.empty()) name = foundation::id_name(static_cast<u64>(actor.nodeid), foundation::IdKind::Actor);
    return "\"" + name + "\"";
}

void erase_one(std::vector<u32>& ids, u32 id) {
    const auto it = std::find(ids.begin(), ids.end(), id);
    if (it == ids.end()) return;
    *it = ids.back();
    ids.pop_back();
}

bool is_material_input(const Resource& r) {
    return std::holds_alternative<MaterialBody>(r.body) || std::holds_alternative<MaterialEditBody>(r.body)
        || std::holds_alternative<TextureBody>(r.body);
}

ValidationIssue dangling_reference_issue(const std::string* from_label, std::string_view role, std::vector<ActorId> actors) {
    return make_issue(Severity::Blocking, "VAL.REF.ACTOR",
        (from_label != nullptr ? *from_label : std::string("A gameplay object"))
            + (role.empty() ? std::string(" points at an object")
                            : " points at its " + std::string(role) + " object, which is")
            + " no longer in the level.",
        "Undo the delete that removed it, or delete this object too.", std::move(actors));
}

}  // namespace

// cr15netcustomizationcs.cpp:176 raises when the actor has no CSoundCS; ccomponentlodcs.cpp:466 raises when
// a LOD row's target component is not on its actor. The LOD rule covers sound targets only: sound is the
// one component the editor removes from an actor that stays (IH). Stock levels carry LOD rows whose other
// targets are outside the level's own tables and still load (27 in blank_arena).
std::vector<GameNeededComponent> game_needed_components(const Actor& actor, std::span<const u64> sound_owners) {
    static const CsNameHash kSound = system_of("CSoundCRWin10");
    static const CsNameHash kAmbient = system_of("CAmbientSoundCRWin10");
    static const CsNameHash kLod = system_of("CComponentLODCRWin10");
    // A LOD row names its target's system by component-space key: rad_hash of the system's cs name.
    static const u64 kSoundKey = static_cast<u64>(rad_hash("ncaSound"));
    static const u64 kAmbientKey = static_cast<u64>(rad_hash("AmbientSound"));
    static const NestedFieldRef kTarget = nested_or_null(kLod, "lods", "component");
    static const NestedFieldRef kTargetType = nested_or_null(kLod, "lods", "componenttype");
    std::vector<GameNeededComponent> out;
    // The customization and dialogue tables are carried, not modelled, so their owners come from the carried files.
    if (std::binary_search(sound_owners.begin(), sound_owners.end(), static_cast<u64>(actor.nodeid))) {
        out.push_back({kSound, Symbol64{}, "sound emitter", "the player customization or dialogue lines it plays"});
    }
    for (const ComponentInstance& comp : actor.components) {
        if (comp.system == kLod && !kTarget.is_null() && !kTargetType.is_null()) {
            const std::vector<const FieldValue*> names = NestedAccess::read(comp, kTarget);
            const std::vector<const FieldValue*> types = NestedAccess::read(comp, kTargetType);
            for (std::size_t i = 0; i < names.size() && i < types.size(); ++i) {
                const std::optional<u64> type = held_u64(types[i]);
                const std::optional<u64> name = held_u64(names[i]);
                if (!type || !name) continue;
                if (*type == kSoundKey) {
                    out.push_back({kSound, static_cast<Symbol64>(*name), "sound emitter", "its level-of-detail switching"});
                } else if (*type == kAmbientKey) {
                    out.push_back({kAmbient, static_cast<Symbol64>(*name), "ambient sound", "its level-of-detail switching"});
                }
            }
        }
    }
    return out;
}

bool game_needs(const Actor& actor, const ComponentInstance& comp, std::span<const u64> sound_owners) {
    for (const GameNeededComponent& need : game_needed_components(actor, sound_owners)) {
        if (need.system == comp.system && (need.instance == Symbol64{} || need.instance == comp.instance_name)) return true;
    }
    return false;
}


StoredMode inferred_mode(bool has_goals, bool lists_map_settings) noexcept {
    if (has_goals) return StoredMode::Arena;
    return lists_map_settings ? StoredMode::Combat : StoredMode::Social;
}

std::vector<ValidationIssue> light_issues(std::span<const SceneLight> lights) {
    std::vector<ValidationIssue> out;
    const std::string fix_light = "Select the light in the Scene list and correct it in Details, or undo the edit.";
    const Status legal = check_lights(lights);
    for (const Diagnostic& d : legal.diagnostics()) {
        if (d.severity != Severity::Blocking) continue;
        out.push_back(make_issue(Severity::Blocking, d.code, "Light: " + d.message + ".", fix_light));
    }

    std::size_t live = 0, points = 0, spots = 0, shadow_spots = 0;
    std::map<u64, std::vector<std::string>> by_engine_id;
    for (const SceneLight& light : lights) {
        const LightFields f = read_fields(light);
        const std::string name = "\"" + light.name + "\"";
        if (use_of(light) != LightUse::BakedOnly) {
            ++live;
            if (f.kind == LightKind::Point) ++points;
            if (f.kind == LightKind::Spot) ++spots;
        }
        if (f.kind == LightKind::Spot && f.live_shadow) ++shadow_spots;
        by_engine_id[light_engine_id(light)].push_back(light.name);
        if (f.intensity == 0.f) {
            out.push_back(make_issue(Severity::Info, "LIGHT.ZERO", "Light " + name + " has brightness 0, so it lights nothing.",
                                     "Raise its Brightness, or delete it."));
        }
        if (f.kind != LightKind::Directional && f.light_mask == 0) {
            out.push_back(make_issue(Severity::Warning, "LIGHT.MASK_NONE", "Light " + name + " lights no surfaces (its surface mask is 0).",
                                     "Set Lights surfaces to All under Advanced."));
        }
        // The game never runs a baked-only light, so its reach costs nothing there.
        if (f.kind != LightKind::Directional && use_of(light) != LightUse::BakedOnly && f.range > kStockMaxLightRange) {
            out.push_back(make_issue(Severity::Warning, "LIGHT.RANGE",
                                     "Light " + name + " reaches " + std::to_string(static_cast<int>(f.range)) + " m, further than any light in "
                                         "the original maps (" + std::to_string(static_cast<int>(kStockMaxLightRange)) + " m).",
                                     "Lower its Reach unless the light really must cover that far."));
        }
    }
    for (const auto& [engine_id, names] : by_engine_id) {
        if (names.size() < 2) continue;
        std::string list;
        for (const std::string& n : names) list += (list.empty() ? "\"" : ", \"") + n + "\"";
        out.push_back(make_issue(Severity::Warning, "LIGHT.ID_CLASH", "Lights " + list + " share one script id, so a script that "
                                 "changes one of them may change the other.",
                                 "If you added one of them, delete it and add a fresh light; one original map ships such a pair."));
    }
    if (shadow_spots > kMaxLiveShadowSpots) {
        out.push_back(make_issue(Severity::Warning, "LIGHT.SHADOW_SPOTS",
                                 std::to_string(shadow_spots) + " spot lights cast live shadows; the game draws at most "
                                     + std::to_string(kMaxLiveShadowSpots) + ".",
                                 "Turn Live shadow off on the spots that matter least."));
    }
    if (live > kStockMaxLightRows || points > kStockMaxPointLights || spots > kStockMaxSpotLights) {
        out.push_back(make_issue(Severity::Warning, "LIGHT.COUNT",
                                 "This level has " + std::to_string(live) + " lights the game runs (" + std::to_string(points) + " point, "
                                     + std::to_string(spots) + " spot); the busiest original map has " + std::to_string(kStockMaxLightRows)
                                     + " (" + std::to_string(kStockMaxPointLights) + " point, " + std::to_string(kStockMaxSpotLights) + " spot).",
                                 "The game was never tested with more; check the frame rate in game."));
    }
    std::stable_sort(out.begin(), out.end(), [](const ValidationIssue& a, const ValidationIssue& b) { return a.code < b.code; });
    return out;
}

std::vector<ValidationIssue> material_issues(const Document& doc) {
    static const Symbol64 kTintHandles[] = {rad_hash("layer0.basecolor.tint"), rad_hash("layer0.emissive.tint"),
                                            rad_hash("layer0_emissive_tint_color")};
    std::vector<ValidationIssue> issues;
    const auto key_of = [](const Resource& r) {
        char hex[20];
        std::snprintf(hex, sizeof hex, "%016llX", static_cast<unsigned long long>(static_cast<u64>(r.name)));
        return std::string(hex);
    };
    const auto check_slots = [&](const Resource& r, std::vector<u64>& inputs) {
        std::sort(inputs.begin(), inputs.end());
        if (std::adjacent_find(inputs.begin(), inputs.end()) != inputs.end()) {
            issues.push_back(make_issue(Severity::Blocking, "MAT.TEXTURE.TWICE",
                                        "material " + key_of(r) + " binds two textures to one slot",
                                        "Reset the slot in Details > Look, then choose its texture again."));
        }
    };
    const auto check_params = [&](const Resource& r, const std::vector<MaterialParam>& params) {
        for (const MaterialParam& p : params) {
            const std::size_t n = std::min<std::size_t>(p.count, p.value.size());
            if (!std::all_of(p.value.begin(), p.value.begin() + n, [](f32 v) { return std::isfinite(v); })) {
                issues.push_back(make_issue(Severity::Blocking, "MAT.PARAM.NONFINITE",
                                            "material " + key_of(r) + " holds a property that is not a number",
                                            "Reset the material, then set the property again."));
                continue;
            }
            const bool tint = std::find(std::begin(kTintHandles), std::end(kTintHandles), p.name) != std::end(kTintHandles);
            const std::size_t channels = std::min<std::size_t>(n, 3);
            if (tint && !std::all_of(p.value.begin(), p.value.begin() + channels, [](f32 v) { return v >= 0.f && v <= 1.f; })) {
                issues.push_back(make_issue(Severity::Blocking, "MAT.TINT_RANGE",
                                            "material " + key_of(r) + " has a colour channel outside 0 to 1, which the game does not use",
                                            "Pick the colour again in Details > Look."));
            }
        }
    };
    std::vector<ResourceId> textures;
    for (const Resource& r : doc.resources) {
        if (std::holds_alternative<TextureBody>(r.body)) textures.push_back(r.id);
    }
    std::sort(textures.begin(), textures.end());
    const auto check_bound = [&](const Resource& r, const std::vector<TextureBinding>& bindings) {
        for (const TextureBinding& b : bindings) {
            if (std::binary_search(textures.begin(), textures.end(), b.texture)) continue;
            issues.push_back(make_issue(Severity::Blocking, "MAT.TEXTURE.MISSING",
                                        "material " + key_of(r) + " samples a texture the project no longer holds",
                                        "Choose the slot's texture again in Details > Look, or reset the slot."));
        }
    };
    for (const Resource& r : doc.resources) {
        if (const auto* body = std::get_if<MaterialBody>(&r.body)) {
            check_params(r, body->params);
            check_bound(r, body->bindings);
            if (body->stock_textures.empty()) continue;
            std::vector<u64> inputs;
            for (const TextureBinding& b : body->bindings) inputs.push_back(static_cast<u64>(b.input_name));
            for (const auto& [input, texture] : body->stock_textures) inputs.push_back(static_cast<u64>(input));
            check_slots(r, inputs);
            continue;
        }
        const auto* edit = std::get_if<MaterialEditBody>(&r.body);
        if (edit == nullptr) continue;
        check_params(r, edit->params);
        check_bound(r, edit->textures);
        for (const TextureTint& t : edit->texture_tints) {
            const f32 channels[] = {t.tint.r, t.tint.g, t.tint.b};
            if (!std::all_of(std::begin(channels), std::end(channels), [](f32 v) { return v >= 0.f && v <= 1.f; })) {
                issues.push_back(make_issue(Severity::Blocking, "MAT.TINT_RANGE",
                                            "material " + key_of(r) + " tints a texture with a colour channel outside 0 to 1",
                                            "Pick the texture's colour again in Details > Look."));
            }
            const HueShift& h = t.hue;
            const auto degrees = [](f32 v) { return v >= 0.f && v < 360.f; };
            if (t.mode == TintMode::HueShift &&
                !(degrees(h.from_lo) && degrees(h.from_hi) && degrees(h.to) && h.sat_scale >= 0.f && h.sat_scale <= 4.f && h.feather >= 0.f && h.feather <= 180.f)) {
                issues.push_back(make_issue(Severity::Blocking, "MAT.TINT_HUE_RANGE",
                                            "material " + key_of(r) + " hue-shifts a texture with hues outside 0 to 360, saturation outside 0 to 4 or feather outside 0 to 180",
                                            "Set the texture's hue shift again in Details > Look."));
            }
        }
        std::vector<u64> inputs;
        for (const TextureBinding& b : edit->textures) inputs.push_back(static_cast<u64>(b.input_name));
        for (const auto& [input, texture] : edit->stock_textures) inputs.push_back(static_cast<u64>(input));
        check_slots(r, inputs);
    }
    return issues;
}

void Validator::reset(const Document& doc, const ValidationContext& ctx) {
    knows_import_ = ctx.import_poses != nullptr;
    if (knows_import_) import_poses_ = *ctx.import_poses;
    else import_poses_.clear();
    rebuild_all(doc, ctx);
}

void Validator::refresh(const Document& doc, const ValidationContext& ctx) {
    refresh_level(doc, ctx, nullptr);
}

void Validator::refresh_level(const Document& doc, const ValidationContext& ctx, const DocIndex* index) {
    const StoredMode stored = stored_mode_;
    const StoredMode family = family_mode_;
    const std::vector<std::string> family_rows = family_rows_held_;
    const bool opened_with_spawns = opened_with_spawns_;
    const bool had_evidence = has_evidence_;
    const ModeEvidence evidence = evidence_;
    take_mode_evidence(doc, ctx);
    const bool mode_changed = stored != stored_mode_ || family != family_mode_ || family_rows != family_rows_held_ || opened_with_spawns != opened_with_spawns_ || had_evidence != has_evidence_ || !(evidence == evidence_);
    if (mode_changed) rebuild_aggregates(doc, index);
    if (rebuild_level(ctx) || mode_changed) compose();
}

void Validator::take_mode_evidence(const Document& doc, const ValidationContext& ctx) {
    stored_mode_ = doc.level.mode;
    family_mode_ = ctx.opened_with_spawns ? ctx.family_mode : StoredMode::Unset;   // stock sections join no game
    family_rows_held_.assign(ctx.family_rows_held.begin(), ctx.family_rows_held.end());
    opened_with_spawns_ = ctx.opened_with_spawns;
    found_by_name_ = ctx.found_by_name;
    listed_kits_.clear();
    for (const KitInstance& kit : doc.level.kits) listed_kits_.push_back(kit.key);
    if (!ctx.mode_census) {
        census_.reset();
    } else if (!census_) {
        census_ = ctx.mode_census();
        for (const Actor& actor : doc.actors) census_->add(actor);
    }
    has_evidence_ = census_ != nullptr;
    evidence_ = has_evidence_ ? census_->evidence(ctx) : ModeEvidence{};
}

void Validator::rebuild_all(const Document& doc, const ValidationContext& ctx) {
    perf::PhaseScope phase(perf::Phase::validator_rebuild_all);
    ++perf::counters().validator_rescans;
    facts_.clear();
    census_.reset();
    nodeid_actors_.clear();
    system_count_.clear();
    resources_.clear();
    children_.clear();
    resource_users_.clear();
    reference_count_.clear();
    dangling_references_ = 0;
    dangling_targets_.clear();
    referrers_.clear();
    material_inputs_.clear();
    duplicate_nodeids_.clear();
    spawns_.clear();
    goals_.clear();
    discs_.clear();
    moved_.clear();
    added_.clear();
    cycle_reporters_.clear();
    object_issues_.clear();
    physics_issues_.clear();
    deleted_ = static_cast<u32>(import_poses_.size());
    facts_.reserve(doc.actors.size());
    for (const Resource& resource : doc.resources) {
        resources_.emplace(static_cast<u32>(resource.id), resource.kind);
        if (is_material_input(resource)) material_inputs_.insert(static_cast<u32>(resource.id));
    }
    materials_ = material_issues(doc);
    for (u32 slot = 0; slot < doc.actors.size(); ++slot) add_facts(doc.actors[slot], slot, ctx);
    for (const auto& [id, facts] : facts_) check_actor(id);
    take_mode_evidence(doc, ctx);
    rebuild_aggregates(doc, nullptr);
    rebuild_level(ctx);
    compose();
}

const Actor* Validator::actor_of(const Document& doc, const DocIndex* index, u32 id) const {
    const std::optional<std::size_t> at = position_of(doc, index, id);
    return at ? &doc.actors[*at] : nullptr;
}

std::optional<std::size_t> Validator::position_of(const Document& doc, const DocIndex* index, u32 id) const {
    std::optional<std::size_t> at;
    if (index != nullptr) {
        at = index->position(static_cast<ActorId>(id));
    } else if (const auto it = facts_.find(id); it != facts_.end()) {
        at = it->second.slot;   // stale after an add or a delete; the id check below catches it
    }
    if (!at || *at >= doc.actors.size() || static_cast<u32>(doc.actors[*at].id) != id) return std::nullopt;
    return at;
}

void Validator::apply(const Document& doc, std::span<const SceneDelta> deltas,
                      const ValidationContext& ctx, const DocIndex* index) {
    perf::PhaseScope phase(perf::Phase::validator_apply);
    if (perf::mutant("validator_full_scan")) index = nullptr;
    const bool skip_dependents = perf::mutant("validator_skip_dependents");
    for (const SceneDelta& delta : deltas) {
        if (delta.kind == DeltaKind::Reset) {
            reset(doc, ctx);
            return;
        }
    }
    std::unordered_set<u32> touched;   // re-read in full
    std::unordered_set<u32> removed;   // last named by ActorRemoved, so absent after the batch
    std::unordered_set<u32> touched_resources;
    std::vector<u32>        moved;
    for (const SceneDelta& delta : deltas) {
        const auto id = static_cast<u32>(delta.actor);
        switch (delta.kind) {
            case DeltaKind::ActorAdded:
                touched.insert(id);
                removed.erase(id);
                break;
            case DeltaKind::ActorRemoved:
                touched.insert(id);
                removed.insert(id);
                break;
            case DeltaKind::ComponentChanged: {
                touched.insert(id);
                // A rename relabels every actor holding the nodeid, and the delta names only the first.
                const auto it = facts_.find(id);
                if (it == facts_.end()) break;
                const auto namesakes = nodeid_actors_.find(static_cast<u64>(it->second.nodeid));
                if (namesakes != nodeid_actors_.end()) touched.insert(namesakes->second.begin(), namesakes->second.end());
                // A child's label names its parent ("Platform · in sound_point"), so a rename relabels the children.
                if (const auto children = children_.find(id); children != children_.end()) {
                    touched.insert(children->second.begin(), children->second.end());
                }
                break;
            }
            case DeltaKind::TransformChanged:
                moved.push_back(id);
                break;
            case DeltaKind::ResourceChanged:
                touched_resources.insert(static_cast<u32>(delta.resource));
                break;
            default:
                // DeltaKind::SlotsShifted rewrites slot words only, and the facts hold no slot word.
                break;
        }
    }
    // A move changes only the pose; a TransformChanged that re-parented the actor is read in full.
    for (u32 id : moved) {
        if (touched.contains(id)) continue;
        const Actor* actor = actor_of(doc, index, id);
        const auto   facts = facts_.find(id);
        if (actor == nullptr || facts == facts_.end() || actor->parent != facts->second.parent || facts->second.platform_rows) {
            touched.insert(id);
        } else if (knows_import_) {
            set_placement(id, placement_of(*actor, import_poses_));
        }
    }
    if (touched.empty() && touched_resources.empty()) {
        refresh_level(doc, ctx, index);   // a level-facts edit (mode, parent) names no actor
        // A light edit names no actor either; its checks are O(lights), so they are simply run again.
        const bool lights_changed = std::any_of(deltas.begin(), deltas.end(), [](const SceneDelta& d) { return d.kind == DeltaKind::LightChanged; });
        if (lights_changed) {
            lights_ = light_issues(doc.lights);
            compose();
        }
        return;
    }
    // A batch naming most of the level (a delete renumbers every later slot) is cheaper rebuilt.
    if (touched.size() * 2 > facts_.size()) {
        rebuild_all(doc, ctx);
        return;
    }

    std::unordered_set<u32> recheck(touched.begin(), touched.end());
    bool                    materials_changed = false;
    for (u32 resource : touched_resources) {
        resources_.erase(resource);
        materials_changed |= material_inputs_.erase(resource) != 0;
        if (const Resource* found = find_resource(doc, static_cast<ResourceId>(resource))) {
            resources_.emplace(resource, found->kind);
            if (is_material_input(*found)) {
                material_inputs_.insert(resource);
                materials_changed = true;
            }
        }
        if (skip_dependents) continue;
        if (const auto users = resource_users_.find(resource); users != resource_users_.end()) {
            recheck.insert(users->second.begin(), users->second.end());
        }
    }
    // Material issues read only material and texture resources; a table rewrite leaves them as they are.
    if (materials_changed) materials_ = material_issues(doc);
    // A cycle a touched actor was in may be broken; its reporter re-checks it.
    recheck.insert(cycle_reporters_.begin(), cycle_reporters_.end());

    std::vector<u32> present;   // slots of the touched actors still in the document
    bool             resolved = true;
    for (u32 id : touched) {
        if (const Actor* actor = actor_of(doc, index, id)) {
            present.push_back(static_cast<u32>(actor - doc.actors.data()));
        } else if (index == nullptr || !removed.contains(id)) {
            // Without an index a deleted actor's stored slot no longer says where the others are.
            resolved = false;
            break;
        }
    }
    if (!resolved) {
        // An add or a delete shifts slots: one pass finds the touched actors and re-reads every slot.
        ++perf::counters().validator_rescans;
        present.clear();
        for (u32 slot = 0; slot < doc.actors.size(); ++slot) {
            const auto id = static_cast<u32>(doc.actors[slot].id);
            if (touched.contains(id)) present.push_back(slot);
            else if (const auto it = facts_.find(id); it != facts_.end()) it->second.slot = slot;
        }
    }
    for (u32 id : touched) {
        drop_facts(static_cast<ActorId>(id));
        if (census_) census_->remove(static_cast<ActorId>(id));
    }
    for (u32 slot : present) {
        add_facts(doc.actors[slot], slot, ctx);
        if (census_) census_->add(doc.actors[slot]);
    }

    for (u32 id : touched) {
        // An added or removed actor decides whether its children's parent exists.
        if (const auto children = children_.find(id); !skip_dependents && children != children_.end()) {
            recheck.insert(children->second.begin(), children->second.end());
        }
        // A cycle the actor now closes runs through its ancestors.
        auto up = facts_.find(id);
        for (std::size_t steps = 0; up != facts_.end() && up->second.parent && steps <= facts_.size(); ++steps) {
            const auto parent = static_cast<u32>(*up->second.parent);
            if (!recheck.insert(parent).second && parent == id) break;
            up = facts_.find(parent);
        }
    }
    for (u32 id : recheck) check_actor(id);
    take_mode_evidence(doc, ctx);
    rebuild_aggregates(doc, index);
    rebuild_level(ctx);
    compose();
}

void Validator::set_placement(u32 id, Placement placement) {
    facts_.at(id).placement = placement;
    moved_.erase(id);
    added_.erase(id);
    if (placement == Placement::Moved) moved_.insert(id);
    else if (placement == Placement::Added) added_.insert(id);
}

void Validator::add_facts(const Actor& actor, u32 slot, const ValidationContext& ctx) {
    static const CsNameHash kSpawn = system_of(registry::kSpawnPointType);
    static const CsNameHash kGoal = system_of(registry::kFlagBaseType);
    static const CsNameHash kDiscFlag = system_of(registry::kFlagType);
    static const CsNameHash kDisc = system_of(registry::kFrisbeeType);
    static const FieldRef kSpawnId = resolve(registry::kSpawnPointType, "id");
    static const FieldRef kSpawnFlags = resolve(registry::kSpawnPointType, "component_flags");
    static const FieldRef kGoalTeam = resolve(registry::kFlagBaseType, "teamid");

    const auto id = static_cast<u32>(actor.id);
    ActorFacts facts;
    facts.nodeid = actor.nodeid;
    facts.parent = actor.parent;
    facts.slot = slot;
    facts.label = quoted_label(actor, ctx);
    facts.nodeid_mismatch = !actor.name.empty() && static_cast<u64>(rad_hash(actor.name)) != static_cast<u64>(actor.nodeid);

    thread_local std::vector<std::pair<u64, u64>> names;
    names.clear();
    facts.systems.reserve(actor.components.size());
    for (const ComponentInstance& comp : actor.components) {
        facts.systems.push_back(comp.system);
        names.emplace_back(static_cast<u64>(comp.system), static_cast<u64>(comp.instance_name));
        for (const auto& [field, value] : comp.fields) {
            if (const ResourceId* ref = std::get_if<ResourceId>(&value.v)) facts.resource_refs.push_back(*ref);
        }
        if (comp.system == kSpawn) {
            const u32 spawn_id = u32_field(comp, kSpawnId).value_or(kUnsetU16);
            const bool primary = model::gameplay::is_primary_spawn(spawn_id, u32_field(comp, kSpawnFlags).value_or(0));
            facts.spawn = SpawnFacts{spawn_id, primary, team_of_spawn(spawn_id, primary)};
        } else if (comp.system == kGoal) {
            facts.goal_team = u32_field(comp, kGoalTeam).value_or(kUnsetU16);
        } else if (comp.system == kDisc || comp.system == kDiscFlag) {
            facts.disc = true;
        }
    }
    facts.game_disc = facts.disc && gameplay_identity(actor) == "the disc";
    thread_local std::vector<GameplayReference> references;
    references.clear();
    gameplay_references(actor, references);
    for (const GameplayReference& ref : references) facts.references.push_back({static_cast<u64>(ref.to), reference_role(ref.field)});
    for (auto& [knob, sentence] : physics::range_problems(actor)) facts.physics_ranges.push_back(std::move(sentence));
    if (ctx.imported_mesh) {
        static const CsNameHash kDrawn   = system_of("CInstanceModelCRWin10");
        static const CsNameHash kBody    = system_of("CPhysicsCRWin10");
        static const CsNameHash kNetId   = system_of("CR15NetIdCRWin10");
        static const FieldRef   kAsset   = resolve("CInstanceModelCRWin10", "asset");
        const auto has = [&](CsNameHash s) { return std::ranges::find(facts.systems, s) != facts.systems.end(); };
        const auto drawn = std::ranges::find(actor.components, kDrawn, &ComponentInstance::system);
        const FieldValue* asset = drawn != actor.components.end() ? FieldAccess::read(*drawn, kAsset) : nullptr;
        const Symbol64* model = asset != nullptr ? std::get_if<Symbol64>(&asset->v) : nullptr;
        std::size_t bodies       = 0;
        bool        stock_named  = false;
        for (const ComponentInstance& c : actor.components) {
            if (c.system != kBody) continue;
            ++bodies;
            stock_named |= c.instance_name == stock_component_name(kBody);
        }
        const bool body_misnamed = bodies != 0 && !stock_named;
        const bool extra_body    = stock_named && bodies > 1;
        if (model != nullptr && (bodies == 0 || body_misnamed || extra_body || !has(kNetId)) && ctx.imported_mesh(static_cast<u64>(*model))) {
            if (bodies == 0) facts.movable_import_missing.push_back("a physics body (CPhysicsCR), so its collision would not move with it");
            if (body_misnamed) {
                facts.movable_import_missing.push_back(
                    "its physics body under the name scripts address (ncaPhysics), so a script's Enable Collision leaves its collision on");
            }
            if (!has(kNetId)) facts.movable_import_missing.push_back("a network id (CR15NetIdCR), so other headsets would not track it");
            facts.movable_extra_body = extra_body;
        }
    }
    std::sort(names.begin(), names.end());
    if (const auto dup = std::adjacent_find(names.begin(), names.end()); dup != names.end()) {
        facts.duplicate_component = static_cast<Symbol64>(dup->second);
    }
    for (const SiblingRule& rule : sibling_rules()) {
        if (std::find(facts.systems.begin(), facts.systems.end(), rule.owner) == facts.systems.end()) continue;
        for (std::size_t i = 0; i < rule.required.size(); ++i) {
            if (std::find(facts.systems.begin(), facts.systems.end(), rule.required[i]) == facts.systems.end()) {
                facts.missing_siblings.push_back(rule.required_labels[i]);
                facts.missing_siblings_owner = rule.owner_label;
            }
        }
    }
    for (const GameNeededComponent& need : game_needed_components(actor, ctx.sound_owners)) {
        const bool present = std::any_of(names.begin(), names.end(), [&](const std::pair<u64, u64>& n) {
            return n.first == static_cast<u64>(need.system)
                && (need.instance == Symbol64{} || n.second == static_cast<u64>(need.instance));
        });
        if (!present) facts.missing_needed.push_back(need);
    }

    for (CsNameHash system : facts.systems) ++system_count_[static_cast<u64>(system)];
    const auto nodeid = static_cast<u64>(actor.nodeid);
    std::vector<u32>& namesakes = nodeid_actors_[nodeid];
    namesakes.push_back(id);
    if (namesakes.size() == 2) duplicate_nodeids_.insert(nodeid);
    if (namesakes.size() == 1) {
        if (import_poses_.contains(nodeid)) --deleted_;
        if (const auto refs = reference_count_.find(nodeid); refs != reference_count_.end()) {
            dangling_references_ -= refs->second;
            dangling_targets_.erase(nodeid);
        }
    }
    for (const ReferenceFact& ref : facts.references) {
        ++reference_count_[ref.target];
        referrers_[ref.target].push_back(id);
        if (!nodeid_actors_.contains(ref.target)) {
            ++dangling_references_;
            dangling_targets_.insert(ref.target);
        }
    }
    if (facts.parent) children_[static_cast<u32>(*facts.parent)].push_back(id);
    std::vector<ResourceId> used = facts.resource_refs;
    std::sort(used.begin(), used.end());
    used.erase(std::unique(used.begin(), used.end()), used.end());
    for (ResourceId resource : used) resource_users_[static_cast<u32>(resource)].push_back(id);
    if (facts.spawn) spawns_.insert(id);
    if (facts.goal_team) goals_.insert(id);
    if (facts.disc) discs_.insert(id);
    const Placement placement = knows_import_ ? placement_of(actor, import_poses_) : Placement::AsImported;
    facts.platform_rows = has_platform_rows(actor);
    if (facts.platform_rows) {
        const auto stock = knows_import_ ? import_poses_.find(static_cast<u64>(actor.nodeid)) : import_poses_.end();
        facts.rows_left_behind = platform_rows_left_behind(actor, stock != import_poses_.end() ? &stock->second : nullptr);
    }
    facts_[id] = std::move(facts);
    set_placement(id, placement);
}

void Validator::drop_facts(ActorId actor) {
    const auto id = static_cast<u32>(actor);
    const auto it = facts_.find(id);
    if (it == facts_.end()) return;
    const ActorFacts& facts = it->second;
    for (CsNameHash system : facts.systems) {
        const auto count = system_count_.find(static_cast<u64>(system));
        if (--count->second == 0) system_count_.erase(count);
    }
    for (const ReferenceFact& ref : facts.references) {
        const auto refs = reference_count_.find(ref.target);
        const bool last = --refs->second == 0;
        if (last) reference_count_.erase(refs);
        const auto from = referrers_.find(ref.target);
        erase_one(from->second, id);
        if (from->second.empty()) referrers_.erase(from);
        if (!nodeid_actors_.contains(ref.target)) {
            --dangling_references_;
            if (last) dangling_targets_.erase(ref.target);
        }
    }
    const auto nodeid = static_cast<u64>(facts.nodeid);
    const auto namesakes = nodeid_actors_.find(nodeid);
    erase_one(namesakes->second, id);
    if (namesakes->second.size() == 1) duplicate_nodeids_.erase(nodeid);
    if (namesakes->second.empty()) {
        nodeid_actors_.erase(namesakes);
        if (import_poses_.contains(nodeid)) ++deleted_;
        if (const auto refs = reference_count_.find(nodeid); refs != reference_count_.end()) {
            dangling_references_ += refs->second;
            dangling_targets_.insert(nodeid);
        }
    }
    if (facts.parent) {
        const auto siblings = children_.find(static_cast<u32>(*facts.parent));
        erase_one(siblings->second, id);
        if (siblings->second.empty()) children_.erase(siblings);
    }
    for (ResourceId resource : facts.resource_refs) {
        const auto users = resource_users_.find(static_cast<u32>(resource));
        if (users == resource_users_.end()) continue;
        erase_one(users->second, id);
        if (users->second.empty()) resource_users_.erase(users);
    }
    spawns_.erase(id);
    goals_.erase(id);
    discs_.erase(id);
    moved_.erase(id);
    added_.erase(id);
    facts_.erase(it);
}

LayoutDelta Validator::layout() const {
    LayoutDelta delta;
    if (!knows_import_) return delta;
    for (u32 id : moved_) delta.moved.push_back(static_cast<ActorId>(id));
    for (u32 id : added_) delta.added.push_back(static_cast<ActorId>(id));
    delta.deleted = deleted_;
    return delta;
}

// The per-object rules for one actor; they read its facts, its parent chain and the resources.
void Validator::check_actor(u32 raw) {
    object_issues_.erase(raw);
    physics_issues_.erase(raw);
    cycle_reporters_.erase(raw);
    const auto it = facts_.find(raw);
    if (it == facts_.end()) return;
    const ActorFacts& facts = it->second;
    const auto id = static_cast<ActorId>(raw);
    std::vector<ValidationIssue> found;
    if (facts.nodeid_mismatch) {
        found.push_back(make_issue(Severity::Blocking, "VAL.NAME.MISMATCH",
            facts.label + " has a name that does not match its internal id, so scripts "
                          "looking for it by name will not find it.",
            "Duplicate the object and delete the original to give it a fresh id.", {id}));
    }
    if (facts.duplicate_component) {
        found.push_back(make_issue(Severity::Blocking, "VAL.COMPONENT.DUPLICATE",
            facts.label + " has two components of the same type with the same name; "
                          "the game only loads one of them.",
            "Undo the change that added the second one.", {id}));
    }
    for (const GameNeededComponent& need : facts.missing_needed) {
        found.push_back(make_issue(Severity::Blocking, "VAL.COMPONENT.NEEDED",
            facts.label + " has no " + std::string(need.what) + ", which the game needs for " + std::string(need.why)
                + ", so the level will not load or its lines will not play.",
            need.instance == Symbol64{} ? "Fix adds it back, or delete the object." : "Undo the change that removed it, or delete the object.",
            {id}));
        if (need.instance == Symbol64{}) found.back().adds_components.push_back(need.system);
    }
    if (!facts.missing_siblings.empty()) {
        std::string missing;
        for (std::size_t i = 0; i < facts.missing_siblings.size(); ++i) {
            if (i != 0) missing += i + 1 == facts.missing_siblings.size() ? " and " : ", ";
            missing += facts.missing_siblings[i];
        }
        const bool button = facts.missing_siblings_owner == "button";
        found.push_back(make_issue(Severity::Blocking, "VAL.SIBLINGS.MISSING",
            button ? facts.label + " is a button without its " + missing + " component, which every stock button carries."
                   : facts.label + " is a model without its " + missing + " component, so the level will not load.",
            button ? "Delete it and add it again from Library > Gameplay."
                   : "Delete it and add the model again from the Library.", {id}));
    }
    if (facts.parent && !facts_.contains(static_cast<u32>(*facts.parent))) {
        found.push_back(make_issue(Severity::Blocking, "VAL.PARENT.MISSING",
            facts.label + " is attached to an object that no longer exists.",
            "Under Moves with in Details, choose another object or none.", {id}));
        found.back().quick_fix = IssueFix::MoveToTop;
    } else if (facts.parent) {
        // A cycle through this actor: walking up returns to it. Reported once, by its lowest id.
        std::optional<ActorId> up = facts.parent;
        ActorId lowest = id;
        for (std::size_t steps = 0; up && steps <= facts_.size(); ++steps) {
            if (*up == id) {
                if (lowest != id) break;
                found.push_back(make_issue(Severity::Blocking, "VAL.PARENT.CYCLE",
                    facts.label + " is attached to itself through its own children.",
                    "Under Moves with in Details, choose none.", {id}));
                found.back().quick_fix = IssueFix::MoveToTop;
                cycle_reporters_.insert(raw);
                break;
            }
            lowest = std::min(lowest, *up);
            const auto parent = facts_.find(static_cast<u32>(*up));
            up = parent != facts_.end() ? parent->second.parent : std::nullopt;
        }
    }
    for (ResourceId ref : facts.resource_refs) {
        if (resources_.contains(static_cast<u32>(ref))) continue;
        found.push_back(make_issue(Severity::Blocking, "VAL.REF.RESOURCE",
            facts.label + " uses a mesh, material or other asset that is no longer in the level.",
            "Pick another asset in Details, or delete the object.", {id}));
        break;
    }
    if (const std::optional<RowsLeftBehind>& behind = facts.rows_left_behind) {
        char gap[32];
        const f32 dx = behind->at.x - behind->home.x, dy = behind->at.y - behind->home.y, dz = behind->at.z - behind->home.z;
        std::snprintf(gap, sizeof gap, "%.2f m", static_cast<double>(std::sqrt(dx * dx + dy * dy + dz * dz)));
        const std::string where = facts.label + " stands " + gap + " from where its Moving platform rows start, so when it starts moving in game it ";
        if (behind->stock_pose) {
            found.push_back(make_issue(Severity::Warning, "VAL.MOVER.LEFT_BEHIND",
                where + "jumps back to where the level had it and seems to disappear.",
                "Fix (Make it move from where it stands) carries its rows by the same move the object made, keeping their length and direction.", {id}));
        } else {
            found.push_back(make_issue(Severity::Warning, "VAL.MOVER.LEFT_BEHIND_UNSURE",
                where + "jumps away and seems to disappear. The editor cannot tell which row it rests on.",
                "Fix (Make it move from where it stands, then check it) moves its rows so the first one starts where it stands. "
                "Check the Movement card afterwards; it is not part of Fix all safe.", {id}));
        }
    }
    if (!found.empty()) object_issues_.emplace(raw, std::move(found));

    std::vector<ValidationIssue> physics;
    for (const std::string& sentence : facts.physics_ranges) {
        physics.push_back(make_issue(Severity::Warning, "VAL.PHYSICS.RANGE", facts.label + ": " + sentence,
            "Select it and set the value under Physics in Details, or press its reset button.", {id}));
    }
    for (std::string_view missing : facts.movable_import_missing) {
        ValidationIssue& issue = physics.emplace_back(make_issue(Severity::Warning, "VAL.MOVABLE.INCOMPLETE",
            facts.label + " is a moving imported model without " + std::string(missing) + ".",
            "Press this problem's fix, or right-click the object, Make it move, Allow scripts to move it (prefab.apply movable): either adds what is "
            "missing and renames its physics body to ncaPhysics, keeping the object's id and place.", {id}));
        issue.quick_fix = IssueFix::MakeMovable;
    }
    if (facts.movable_extra_body) {
        physics.push_back(make_issue(Severity::Warning, "VAL.MOVABLE.INCOMPLETE",
            facts.label + " is a moving imported model with a second physics body (CPhysicsCR) beside ncaPhysics: a script's Enable "
            "Collision turns only ncaPhysics off, so the other body's collision stays on.",
            "Select it and remove the extra Physics component in Details.", {id}));
    }
    if (!physics.empty()) physics_issues_.emplace(raw, std::move(physics));
}

// The rules over many actors: limits, shared ids, gameplay references, spawns, goals and the disc.
void Validator::rebuild_aggregates(const Document& doc, const DocIndex* index) {
    switch (stored_mode_) {
        case StoredMode::Arena: mode_ = LevelMode::Arena; break;
        case StoredMode::Combat: mode_ = LevelMode::Combat; break;
        case StoredMode::Social: mode_ = LevelMode::Social; break;
        case StoredMode::Unset:
            switch (family_mode_ != StoredMode::Unset ? family_mode_ : inferred_mode(!goals_.empty(), evidence_.lists_map_settings)) {
                case StoredMode::Arena: mode_ = LevelMode::Arena; break;
                case StoredMode::Combat: mode_ = LevelMode::Combat; break;
                default: mode_ = LevelMode::Social; break;
            }
            break;
    }

    lights_ = light_issues(doc.lights);
    limits_.clear();
    if (facts_.size() >= kU16Ceiling) {
        limits_.push_back(make_issue(Severity::Blocking, "VAL.LIMIT.ACTORS",
            "This level has " + std::to_string(facts_.size()) + " objects; the game can hold at most "
                + std::to_string(kU16Ceiling - 1) + ".",
            "Delete objects until the count is below the limit."));
    }
    std::vector<std::pair<u64, u32>> crowded;
    for (const auto& [system, count] : system_count_) {
        if (count >= kU16Ceiling) crowded.emplace_back(system, count);
    }
    std::sort(crowded.begin(), crowded.end());
    for (const auto& [system, count] : crowded) {
        limits_.push_back(make_issue(Severity::Blocking, "VAL.LIMIT.COMPONENTS",
            std::to_string(count) + " objects use the same component type; the game can hold at most "
                + std::to_string(kU16Ceiling - 1) + " of one type.",
            "Delete some of those objects."));
    }

    duplicates_.clear();
    for (u64 nodeid : duplicate_nodeids_) {
        std::vector<u32> raw = nodeid_actors_.at(nodeid);
        std::sort(raw.begin(), raw.end());
        std::vector<ActorId> actors;
        for (u32 id : raw) actors.push_back(static_cast<ActorId>(id));
        duplicates_.push_back(make_issue(Severity::Blocking, "VAL.NAME.DUPLICATE",
            plural(actors.size(), "object shares", "objects share") + " the internal id of "
                + facts_.at(raw.front()).label + "; the game can only find one of them.",
            "Delete the copies, then use Duplicate to make new ones.", actors));
    }

    // ── Gameplay references: an actor a gameplay table names must exist (X3). They are listed in
    // document order; the referrers' facts give them without walking the document when positions are known.
    references_.clear();
    if (dangling_references_ != 0 && !add_dangling_references(doc, index)) {
        references_.clear();
        for (const GameplayReference& ref : gameplay_references(doc)) {
            if (nodeid_actors_.contains(static_cast<u64>(ref.to))) continue;
            const Actor* from = find_actor_by_nodeid(doc, ref.from);
            std::vector<ActorId> actors;
            if (from != nullptr) actors.push_back(from->id);
            references_.push_back(dangling_reference_issue(
                from != nullptr ? &facts_.at(static_cast<u32>(from->id)).label : nullptr, reference_role(ref.field),
                std::move(actors)));
        }
    }

    // ── Game mode, goals, disc and spawns (A15, A16).
    spawn_rules_.clear();
    const auto add = [this](Severity severity, std::string code, std::string message, std::string fix,
                            std::vector<ActorId> actors = {}) {
        spawn_rules_.push_back(make_issue(severity, std::move(code), std::move(message), std::move(fix), std::move(actors)));
    };
    std::vector<ActorId> goals_blue, goals_orange, primaries, unknown_spawns;
    std::map<SpawnTeam, std::vector<ActorId>> teams;
    std::map<u32, std::vector<ActorId>> spawn_ids;
    const auto found = [this](u32 raw) { return !found_by_name_ || found_by_name_(static_cast<u64>(facts_.at(raw).nodeid)); };
    bool unfound_goal = false;
    for (u32 raw : goals_) {
        const std::optional<u32> team = facts_.at(raw).goal_team;
        if (!found(raw)) {
            unfound_goal = true;
            continue;
        }
        if (team == 0u) goals_blue.push_back(static_cast<ActorId>(raw));
        if (team == 1u) goals_orange.push_back(static_cast<ActorId>(raw));
    }
    for (u32 raw : spawns_) {
        const SpawnFacts& spawn = *facts_.at(raw).spawn;
        const auto id = static_cast<ActorId>(raw);
        if (spawn.team == SpawnTeam::Primary) primaries.push_back(id);
        else if (spawn.team == SpawnTeam::Unknown) unknown_spawns.push_back(id);
        else teams[spawn.team].push_back(id);
        if (spawn.team != SpawnTeam::Primary) spawn_ids[spawn.id].push_back(id);
    }
    const std::string mode = mode_name(mode_);

    std::size_t spawn_total = primaries.size() + unknown_spawns.size();
    for (const auto& [team, actors] : teams) spawn_total += actors.size();
    // The game takes the main spawn point, or the first one, for a player whose own is missing. With none in the map or its
    // parent it never switches to in-game: no spawn point is found and the state never changes.
    const bool no_spawn_at_all = spawn_total == 0 && evidence_.parent_spawn_ids.empty();
    spawn_shortfall_ = {};
    // Deleting a team's last spawn point is allowed; the map then shows one issue naming every empty team,
    // whose fix adds every spawn point the rules below still want.
    std::vector<SpawnTeam> empty_teams;
    const auto team_empty = [&](SpawnTeam team, u32 add_count) {
        spawn_shortfall_.per_team[team] += add_count;
        empty_teams.push_back(team);
    };
    const auto require_team = [&](SpawnTeam team, u32 minimum, u32 first_id, std::string_view reason) {
        const std::size_t have = teams[team].size();
        if (have >= minimum) return;
        const std::size_t need = minimum - have;
        if (have == 0) return team_empty(team, minimum);
        spawn_shortfall_.per_team[team] += static_cast<u32>(need);
        add(Severity::Warning, "VAL.SPAWN.TOO_FEW",
            "This " + mode + " map has " + plural(have, "spawn point", "spawn points") + " for the "
                + team_name(team) + "; " + std::string(reason) + ".",
            "Click Add spawn points: it adds " + plural(need, "spawn point", "spawn points") + " with ids from "
                + std::to_string(first_id) + " to " + std::to_string(first_id + 15) + ".",
            teams[team]);
        spawn_rules_.back().adds_spawns = true;
    };
    // Stock sublevels, host sections and menus (the celebration rooms, mpl_lobby_b_arena, mnu_master, ...)
    // have no spawn points and load only inside another level, whatever their inferred mode. A stored mode,
    // or spawn points when the level was opened, make a map players join on its own.
    const bool needs_spawns = stored_mode_ != StoredMode::Unset || opened_with_spawns_;
    switch (mode_) {
        case LevelMode::Arena: {
            // mpl_tutorial_arena has goals but only a primary spawn point: a one-player arena. The
            // team minimums apply once the map has team spawn points, or has no spawn point at all.
            if (!needs_spawns || (teams[SpawnTeam::Blue].size() + teams[SpawnTeam::Orange].size() == 0 && !primaries.empty())) break;
            const std::string five = std::to_string(kArenaTeamMinimum);
            const std::string reason = "up to " + five + " players per team can join, so each team should have at least "
                                     + five + " spawn points of its own";
            require_team(SpawnTeam::Blue, kArenaTeamMinimum, 0, reason);
            require_team(SpawnTeam::Orange, kArenaTeamMinimum, 100, reason);
            require_team(SpawnTeam::Spectator, 1, 200, "it should have at least 1 for people who watch");
            if (primaries.empty()) spawn_shortfall_.primary = true;
            break;
        }
        case LevelMode::Combat: {
            std::vector<ActorId> all;
            for (const auto& [team, actors] : teams) {
                if (team != SpawnTeam::Protected) all.insert(all.end(), actors.begin(), actors.end());
            }
            all.insert(all.end(), unknown_spawns.begin(), unknown_spawns.end());
            all.insert(all.end(), primaries.begin(), primaries.end());
            std::sort(all.begin(), all.end());
            // The declared parent's spawn points join the shared pool (war_room's 0-4 and 100-104).
            const std::size_t from_parent = static_cast<std::size_t>(std::count_if(
                evidence_.parent_spawn_ids.begin(), evidence_.parent_spawn_ids.end(), [](u32 id) {
                    return std::find(kProtectedSpawnIds.begin(), kProtectedSpawnIds.end(), id) == kProtectedSpawnIds.end();
                }));
            const std::size_t pool = all.size() + from_parent;
            if (pool == 0) {
                if (!needs_spawns) break;
                // The two teams share the pool, so the fix splits the minimum between them.
                team_empty(SpawnTeam::Blue, (kCombatSpawnMinimum + 1) / 2);
                team_empty(SpawnTeam::Orange, kCombatSpawnMinimum / 2);
            } else if (!all.empty() && pool < kCombatSpawnMinimum) {
                const std::size_t need = kCombatSpawnMinimum - pool;
                spawn_shortfall_.per_team[SpawnTeam::Blue] += static_cast<u32>(need);
                add(Severity::Warning, "VAL.SPAWN.TOO_FEW",
                    "This combat map has " + plural(pool, "spawn point", "spawn points")
                        + (from_parent != 0 ? " counting its parent's" : "") + "; it should have at least "
                        + std::to_string(kCombatSpawnMinimum) + ", because up to 5 players can join.",
                    "Click Add spawn points: it adds " + plural(need, "spawn point", "spawn points") + ".", all);
                spawn_rules_.back().adds_spawns = true;
            }
            break;
        }
        case LevelMode::Social:
            if (needs_spawns && spawn_total == 0) team_empty(SpawnTeam::Social, 1);
            break;
    }
    if (spawn_total == 0 && spawn_shortfall_.empty()) {
        add(Severity::Warning, "VAL.SPAWN.NONE",
            "This map has no spawn points, so nobody can join it on its own; the game can only load it "
            "as part of another level.",
            "If players should start here, set its game mode (Level Rules) and add spawn points (Add Spawn Point).");
    }
    if (mode_ == LevelMode::Combat && !primaries.empty()) {
        add(Severity::Warning, "VAL.SPAWN.PRIMARY",
            "This combat map has a spawn point without a team, and combat maps start players by team. Delete it.",
            primaries.size() == 1 ? std::string("Delete that spawn point.") : std::string("Delete those spawn points."),
            primaries);
    } else if (mode_ == LevelMode::Arena && spawn_total > 0 && primaries.size() != 1 && !(primaries.empty() && !empty_teams.empty())) {
        add(Severity::Warning, "VAL.SPAWN.PRIMARY",
            primaries.empty() ? std::string("This arena map has no main spawn point. Make one of its spawn points the main one.")
                              : "This arena map has " + std::to_string(primaries.size()) + " main spawn points and needs exactly one. Delete the others.",
            primaries.empty() ? "Set one spawn point's id to " + std::to_string(kPrimarySpawnId)
                                    + " in Details; that makes it the primary one."
                              : std::string("Delete all but one of them."),
            primaries);
        // Every team has spawn points here, so making one of them the primary heals it without adding objects.
        if (primaries.empty() && !detail::g_primary_fix_unoffered) {
            spawn_rules_.back().quick_fix = IssueFix::MakePrimarySpawn;
        } else {
            spawn_rules_.back().adds_spawns = primaries.empty() && spawn_shortfall_.primary;
        }
    } else if (mode_ == LevelMode::Social && primaries.size() > 1) {
        // Two stock tutorials have two primaries, so this is only a warning.
        add(Severity::Warning, "VAL.SPAWN.PRIMARY",
            "This social map has " + std::to_string(primaries.size())
                + " main spawn points, so players may start where you don't expect. Delete all but one.",
            "If they start in the wrong place, delete all but one of them.", primaries);
    }
    for (const auto& [spawn_id, actors] : spawn_ids) {
        if (actors.size() < 2) continue;
        add(Severity::Warning, "VAL.SPAWN.DUPLICATE_ID",
            plural(actors.size(), "spawn point uses", "spawn points use") + " the id "
                + std::to_string(spawn_id) + "; players can only be sent to one of them.",
            "In Details, give all but one of them an unused id.", actors);
        spawn_rules_.back().quick_fix = IssueFix::GiveFreeSpawnIds;
    }
    for (ActorId id : unknown_spawns) {
        add(Severity::Warning, "VAL.SPAWN.BAD_ID",
            facts_.at(static_cast<u32>(id)).label + " has spawn id " + std::to_string(facts_.at(static_cast<u32>(id)).spawn->id)
                + ", which is not a slot the game uses.",
            "Click Give free spawn ids: it moves it to a free slot of the team with fewer spawn points. Or set it in the "
            "Details: 0 to 15 for blue, 100 to 115 for orange, 200 to 215 for spectators, or 300 to 315 or 400 to 415 in a "
            "social map.", {id});
        spawn_rules_.back().quick_fix = IssueFix::GiveFreeSpawnIds;
    }
    if (has_evidence_) add_mode_rules(teams);
    // The stored mode's own spawn row (VAL.MODE.*.SPAWNS) may already say the map has none, with the same fix.
    const bool row_offers_fix = std::ranges::any_of(spawn_rules_, [](const ValidationIssue& issue) {
        return issue.adds_spawns && issue.code.starts_with("VAL.MODE.");
    });
    if (!empty_teams.empty() && !row_offers_fix) {
        std::string who;
        for (std::size_t i = 0; i < empty_teams.size(); ++i) {
            if (i != 0) who += i + 1 == empty_teams.size() ? " and " : ", ";
            const SpawnTeam team = empty_teams[i];
            who += team == SpawnTeam::Blue        ? "Team Blue"
                 : team == SpawnTeam::Orange      ? "Team Orange"
                 : team == SpawnTeam::Spectator   ? (i == 0 ? "Spectators" : "spectators")
                                                  : (i == 0 ? "Social players" : "social players");
        }
        const bool one_team = empty_teams.size() == 1
                           && (empty_teams[0] == SpawnTeam::Blue || empty_teams[0] == SpawnTeam::Orange);
        add(no_spawn_at_all ? Severity::Blocking : Severity::Warning, "VAL.SPAWN.TEAM_EMPTY",
            who + (one_team ? " has" : " have") + " no spawn point"
                + (no_spawn_at_all ? ", and neither has anybody else: the game never gets past loading this " + mode + " map."
                                   : ", so they start at another spawn point of this " + mode + " map."),
            "Click Add spawn points: it adds the spawn points this map needs, copied from a stock level when this one "
            "has none left to copy.");
        spawn_rules_.back().adds_spawns = true;
    }
    if (mode_ == LevelMode::Arena) {
        // One issue per missing object: the stored mode's checklist row may already name it.
        const auto said = [this](std::string_view code) {
            return std::ranges::any_of(spawn_rules_, [code](const ValidationIssue& issue) { return issue.code == code; });
        };
        // The game reads the positions of both goals without looking whether it found them.
        if ((goals_blue.empty() || goals_orange.empty()) && !said("VAL.MODE.ARENA.GOALS")) {
            add(Severity::Blocking, "VAL.GOAL.MISSING",
                std::string("This arena map has no ") + (goals_blue.empty() ? "blue" : "orange") + " goal"
                    + (unfound_goal ? " the game can find: it looks the goal up by name, and a copy doesn't carry it." : ".")
                    + " The game crashes while it loads an arena map without both.",
                "Click Restore: it puts the stock goal back, copied from the game's own level.");
            spawn_rules_.back().restores_kit = "arena_match";
        }
        if (std::ranges::none_of(discs_, found) && !said("VAL.MODE.ARENA.DISC")) {
            add(Severity::Warning, "VAL.DISC.MISSING",
                discs_.empty() ? "This arena map has no disc."
                               : "This arena map has no disc the game can find: it looks the disc up by name, and a copy doesn't carry it.",
                "Click Restore: it puts the stock disc back, copied from the game's own level.");
            spawn_rules_.back().restores_kit = "arena_match";
        }
    }
    // The game's own levels stay unmentioned.
    std::vector<ActorId> discs;
    for (const u32 id : discs_)
        if (facts_.at(id).game_disc) discs.push_back(static_cast<ActorId>(id));
    if (discs.size() > 1 && (!knows_import_ || std::ranges::any_of(discs, [this](ActorId id) { return added_.contains(static_cast<u32>(id)); }))) {
        add(Severity::Info, "VAL.DISC.MORE",
            "This map has more than one disc. If the map's scripts run the match on a game server, a copied disc scores like the main one, and after a goal both are put back. By the server's own rules only the main disc scores and is put back.",
            "If every disc is to count, let the map's scripts run the match. Delete the discs you don't want.", std::move(discs));
    }

}

// The dangling references in gameplay_references(doc) order: by the host's position, then the host's own order.
// False when a position is unknown; the caller then walks the document.
bool Validator::add_dangling_references(const Document& doc, const DocIndex* index) {
    std::vector<std::pair<std::size_t, u32>> hosts;   // (position, id)
    for (u64 target : dangling_targets_) {
        for (u32 id : referrers_.at(target)) {
            const std::optional<std::size_t> at = position_of(doc, index, id);
            if (!at) return false;
            hosts.emplace_back(*at, id);
        }
    }
    std::sort(hosts.begin(), hosts.end());
    hosts.erase(std::unique(hosts.begin(), hosts.end()), hosts.end());
    for (const auto& [at, id] : hosts) {
        const ActorFacts& facts = facts_.at(id);
        // find_actor_by_nodeid(doc, host nodeid): the namesake first in document order.
        std::size_t first_at = at;
        u32         first = id;
        for (u32 namesake : nodeid_actors_.at(static_cast<u64>(facts.nodeid))) {
            const std::optional<std::size_t> namesake_at = position_of(doc, index, namesake);
            if (!namesake_at) return false;
            if (*namesake_at < first_at) {
                first_at = *namesake_at;
                first = namesake;
            }
        }
        for (const ReferenceFact& ref : facts.references) {
            if (nodeid_actors_.contains(ref.target)) continue;
            references_.push_back(dangling_reference_issue(&facts_.at(first).label, ref.role,
                                                           std::vector<ActorId>{static_cast<ActorId>(first)}));
        }
    }
    return true;
}

void Validator::add_objective_gaps() {
    // A path below its minimum or a missing cart is already one issue with the same Restore.
    const bool payload_said = std::ranges::any_of(spawn_rules_, [](const ValidationIssue& issue) {
        return issue.code == "VAL.MODE.PAYLOAD.PATH" || issue.code == "VAL.MODE.PAYLOAD.CART";
    });
    const auto listed = [&](std::string_view kit) { return std::ranges::find(listed_kits_, kit) != listed_kits_.end(); };
    // Every combat blank keeps Dyson's own capture point without its zone, because scripts of the match name that object. In a
    // deathmatch or payload map it is no objective. A capture point somebody places has another nodeid, and is checked.
    constexpr u64 kDysonCapturePoint = 0x511822C28F234D84ull, kDysonZone = 0xBF3E7E0FAB60246Dull;
    const bool    no_capture = listed("combat_match") && !listed("combat_capture_point");
    for (const ObjectiveGap& gap : evidence_.objective_gaps) {
        if (gap.kind == ObjectiveGap::Kind::CaptureZone && no_capture && gap.nodeid == kDysonCapturePoint && gap.target == kDysonZone) {
            if (listed("combat_payload")) continue;
            spawn_rules_.push_back(make_issue(Severity::Info, "VAL.COMBAT.OBJECTIVE_TO_PLACE",
                "Still to place: something to fight over, such as a capture point. Until then a round only ends when its time is up.",
                "Click Add a capture point, then move it to where the teams should meet."));
            spawn_rules_.back().restores_kit = "combat_capture_point";
            continue;
        }
        if (payload_said && gap.kind == ObjectiveGap::Kind::TrackCut) continue;
        const auto held = nodeid_actors_.find(gap.nodeid);
        if (held == nodeid_actors_.end() || held->second.empty()) continue;
        const u32 id = held->second.front();
        const std::string& label = facts_.at(id).label;
        std::string      code, message;
        std::string_view fix;   // literals only; assigning them into a std::string trips MSVC 14.38's false C4789
        switch (gap.kind) {
            case ObjectiveGap::Kind::CaptureZone:
                code = "VAL.COMBAT.ZONE_MISSING";
                message = "This capture point's zone isn't in the map: " + label + " names a zone shape that neither this map nor a level loaded with it holds, so no one can capture it.";
                fix = "Click Restore: it puts the stock zone back, copied from the game's own level.";
                break;
            case ObjectiveGap::Kind::TrackStart:
                code = "VAL.COMBAT.TRACK_MISSING";
                message = "This payload cart's track isn't in the map: " + label + " starts at a track point this map doesn't hold, so the cart can't move.";
                fix = "Click Restore: it puts the stock track back, copied from the game's own level.";
                break;
            case ObjectiveGap::Kind::TrackNext:
                code = "VAL.COMBAT.TRACK_BROKEN";
                message = "This track point's next point isn't in the map: " + label + " leads to a track point this map doesn't hold, so the cart stops here.";
                fix = "Click Restore: it puts the stock track point back, copied from the game's own level.";
                break;
            case ObjectiveGap::Kind::TrackCut:
                code = "VAL.COMBAT.TRACK_CUT";
                message = "This payload track stops at " + label + " before its end point: a track point after it was deleted, "
                          "so the cart can't reach the end.";
                fix = "Click Restore: it puts the stock track points back and re-links them, copied from the game's own level.";
                break;
            case ObjectiveGap::Kind::TrackEndNoEvent:
                code = "VAL.COMBAT.TRACK_END_NO_EVENT";
                message = "This payload track's end, " + label + ", sends no Reached event, so the cart reaching it doesn't end the match.";
                fix = "Click Send the stock Reached event: the end then sends the Reached event the game's own track sends.";
                break;
        }
        spawn_rules_.push_back(make_issue(Severity::Warning, std::move(code), std::move(message), std::string(fix), {static_cast<ActorId>(id)}));
        spawn_rules_.back().restores_kit = gap.kind == ObjectiveGap::Kind::CaptureZone ? "combat_capture_point" : "combat_payload";
    }
}

// The stored mode's checklist, combat's team spawns and its objective (section 10.6).
void Validator::add_mode_rules(std::map<SpawnTeam, std::vector<ActorId>>& teams) {
    const auto add = [this](Severity severity, std::string code, std::string message, std::string fix) {
        spawn_rules_.push_back(make_issue(severity, std::move(code), std::move(message), std::move(fix)));
    };
    bool parent_row_unmet = false;
    // A stock copy with no stored mode is checked against its family's list (family_mode_ is set only for a level
    // players join): every required object it held when opened and has lost since is flagged.
    const bool by_family = stored_mode_ == StoredMode::Unset;
    const StoredMode rows_mode = by_family ? family_mode_ : stored_mode_;
    if (rows_mode != StoredMode::Unset) {
        for (const ModeRowResult& row : evidence_.rows) {
            if (row.mode != rows_mode || row.have >= row.min) continue;
            if (by_family && std::ranges::find(family_rows_held_, row.id) == family_rows_held_.end()) continue;
            // A sub-mode's rows apply once the level holds its objective or was made for it (its kit is listed).
            if (!row.objective_present && std::ranges::find(listed_kits_, row.kit) == listed_kits_.end()) continue;
            const bool parent_row = row.kind == "level-fact" && row.subject.starts_with("parent=");
            if (parent_row && evidence_.parent_level.empty()) continue;   // VAL.LEVEL.NO_PARENT says it
            parent_row_unmet |= parent_row;
            // Its one-click Add spawn points stands in for VAL.SPAWN.TEAM_EMPTY.
            const bool adds_spawns = row.kind == "role" && row.subject == "spawn" && !spawn_shortfall_.empty();
            // A kit sets the parent only while it adds something, so the parent's fix is the setting itself.
            // A blank map starts without the launch tubes: something to place, not a mistake. Tubes it had are missed.
            const auto listed = [&](std::string_view kit) { return std::ranges::find(listed_kits_, kit) != listed_kits_.end(); };
            const bool to_place = row.subject == "launcher" && row.have == 0 && listed("arena_match") && !listed(row.kit);
            const bool parent_has_spawns = row.subject == "spawn" && !evidence_.parent_spawn_ids.empty();
            add(to_place ? Severity::Info : parent_has_spawns ? Severity::Warning : row.severity, "VAL.MODE." + row.id,
                to_place ? "Still to place: the launch tubes players ride into the arena. Without them players float in from their spawn points."
                         : row.sentence,
                parent_row    ? "Set Parent level to " + row.subject.substr(std::string_view("parent=").size()) + " in Map settings."
                : adds_spawns ? "Click Add spawn points: it adds the spawn points this map needs, copied from a stock level."
                              : "Click Restore: it adds only what is missing, copied from the game's own level.");
            spawn_rules_.back().adds_spawns = adds_spawns;
            if (!parent_row && !adds_spawns) spawn_rules_.back().restores_kit = row.kit;
        }
    }
    add_objective_gaps();
    if (mode_ != LevelMode::Combat) return;
    // One gap, one issue: an unmet parent row, or VAL.LEVEL.NO_PARENT, already says the parent is wrong.
    if (!parent_row_unmet && !evidence_.parent_level.empty()) {
        const auto has_slot = [&](SpawnTeam team, u32 first) {
            if (!teams[team].empty()) return true;
            return std::any_of(evidence_.parent_spawn_ids.begin(), evidence_.parent_spawn_ids.end(),
                               [first](u32 id) { return id >= first && id < first + 16; });
        };
        const bool blue = has_slot(SpawnTeam::Blue, 0), orange = has_slot(SpawnTeam::Orange, 100);
        if (!blue || !orange) {
            const std::string which = !blue && !orange ? "Teams 0 and 1 have" : !blue ? "Team 0 has" : "Team 1 has";
            add(Severity::Warning, "VAL.COMBAT.PARENT",
                which + " no spawn points: neither this combat map nor its parent level gives them one.",
                evidence_.team_spawn_parent.empty()
                    ? std::string("Set Parent level in Map settings to a level whose spawn points serve teams 0 and 1.")
                    : "Set Parent level to " + evidence_.team_spawn_parent + " in Map settings; its spawn points serve both teams.");
        }
    }
    if (evidence_.objectives == 0) {
        add(Severity::Warning, "VAL.COMBAT.NO_OBJECTIVE",
            "This combat map has no objective, so only kills can decide the match when the time is up.",
            "Click Add a capture point: it adds the stock capture point and its zone, copied from the game's own "
            "level. Or set a shorter Round length in Map settings.");
        // one Restore per kit: the issue that names what is missing already offers this one
        constexpr std::string_view kit = "combat_capture_point";
        const bool offered = std::any_of(spawn_rules_.begin(), spawn_rules_.end() - 1,
                                         [&](const ValidationIssue& issue) { return issue.restores_kit == kit; });
        if (!offered || perf::mutant("restore_offered_twice")) spawn_rules_.back().restores_kit = kit;
    }
}

bool Validator::rebuild_level(const ValidationContext& ctx) {
    std::vector<ValidationIssue> head_issues, tail_issues;
    std::vector<ValidationIssue>* out = &head_issues;
    const auto add = [&out](Severity severity, std::string code, std::string message, std::string fix,
                            std::vector<ActorId> actors = {}, std::vector<std::string> details = {}) {
        out->push_back(make_issue(severity, std::move(code), std::move(message), std::move(fix), std::move(actors),
                                  std::move(details)));
    };
    if (ctx.level_name.empty()) {
        add(Severity::Blocking, "VAL.LEVEL.NO_NAME", "This map has no name.",
            "Type a map name in Map settings.");
    }
    const std::string_view parent_level = ctx.parent_level_name.value_or(std::string_view{});
    if (parent_level.empty()) {
        if (ctx.level_name != kRootLevel) {
            add(Severity::Blocking, "VAL.LEVEL.NO_PARENT",
                "This map has no parent level, so the game cannot load the shared multiplayer content.",
                mode_ == LevelMode::Combat && !evidence_.team_spawn_parent.empty()
                    ? "Set Parent level to " + evidence_.team_spawn_parent + " in Map settings; its spawn points serve both teams."
                    : "Set Parent level to " + std::string(kMultiplayerParent) + " in Map settings.");
        }
    } else if (parent_level != kMultiplayerParent && mode_ != LevelMode::Combat) {
        // Stock combat maps hang off mpl_combat_war_room, which itself reaches the multiplayer parent.
        add(Severity::Warning, "VAL.LEVEL.PARENT",
            "This map's parent level is " + std::string(parent_level)
                + ", not the multiplayer parent " + std::string(kMultiplayerParent) + ".",
            "Use " + std::string(kMultiplayerParent) + " unless you know the map needs another parent.");
    }

    out = &tail_issues;
    for (const ShapeKeyClash& clash : ctx.shape_key_clashes) {
        static constexpr std::array<std::string_view, 6> kArrayNames{"point", "line", "sphere", "box", "spline", "convex"};
        const std::string_view kind = clash.shape_array < kArrayNames.size() ? kArrayNames[clash.shape_array] : "unknown";
        char key[24];
        std::snprintf(key, sizeof key, "0x%016llX", static_cast<unsigned long long>(clash.key));
        add(Severity::Blocking, "VAL.SHAPE.KEY_CLASH",
            "The " + std::string(kind) + " shape " + key + " in this map has the same id as a " + std::string(kind)
                + " shape in " + clash.other_level + ", which the game loads with this map, so the game stops with "
                  "an error while loading.",
            "Delete the object that holds this shape and place it again so the shape gets a new id, or pick a "
            "parent level that does not load " + clash.other_level + ".");
    }
    if (!ctx.shape_keys_unread.empty()) {
        add(Severity::Warning, "VAL.SHAPE.KEYS_UNREAD",
            "The shapes of " + plural(ctx.shape_keys_unread.size(), "level", "levels")
                + " the game loads with this map could not be read, so this map's shape ids were not checked "
                  "against them.",
            "Make sure the game's extracted files are set up, then open the map again.", {},
            std::vector<std::string>(ctx.shape_keys_unread.begin(), ctx.shape_keys_unread.end()));
    }
    // ── What the editor carries but cannot edit yet (A12, X7).
    if (ctx.carried != nullptr && !ctx.carried->files.empty()) {
        std::set<std::string_view> kinds;
        for (const CarriedFile& file : ctx.carried->files) kinds.insert(file.type_name);
        add(Severity::Info, "VAL.CARRIED.NOT_EDITABLE",
            plural(kinds.size(), "resource kind", "resource kinds") + " in this level "
                + (kinds.size() == 1 ? "is" : "are") + " not editable yet; they are exported unchanged.",
            "Nothing to do: they ship as they are.", {},
            std::vector<std::string>(ctx.not_yet_editable.begin(), ctx.not_yet_editable.end()));
        for (const std::string& table : ctx.carried_unread) {
            add(Severity::Warning, "VAL.CARRIED.UNREAD",
                "The " + table + " table could not be read, so the mode checks leave its rows out; it is still exported unchanged.",
                "Nothing to do in the editor: the file ships as it is.");
        }
        if (ctx.carried_rule) {
            if (std::optional<ValidationIssue> stale = carried_stale_issue(*ctx.carried, layout(), ctx.bake, ctx.carried_rule)) {
                add(stale->severity, std::move(stale->code), std::move(stale->message), std::move(stale->fix),
                    std::move(stale->actors), std::move(stale->details));
            }
        }
    }

    if (head_issues == level_head_ && tail_issues == level_tail_) return false;
    level_head_ = std::move(head_issues);
    level_tail_ = std::move(tail_issues);
    return true;
}

void Validator::compose() {
    issues_.clear();
    const auto append = [this](const std::vector<ValidationIssue>& section) {
        issues_.insert(issues_.end(), section.begin(), section.end());
    };
    append(limits_);
    append(level_head_);
    for (const auto& [id, found] : object_issues_) append(found);
    append(duplicates_);
    append(references_);
    for (const auto& [id, found] : physics_issues_) append(found);
    append(spawn_rules_);
    append(lights_);
    append(materials_);
    append(level_tail_);
    std::stable_sort(issues_.begin(), issues_.end(), [](const ValidationIssue& a, const ValidationIssue& b) {
        return a.severity > b.severity;
    });
    errors_ = static_cast<std::size_t>(std::count_if(issues_.begin(), issues_.end(), [](const ValidationIssue& i) {
        return i.severity == Severity::Blocking;
    }));
}

std::vector<ActorId> Validator::kept_by_delete(std::span<const ActorId> roots) const {
    std::unordered_set<u32> holds_protected;   // the protected spawns and everything above them
    for (const auto& [id, facts] : facts_) {
        if (!facts.spawn || facts.spawn->team != SpawnTeam::Protected) continue;
        std::optional<u32> at = id;
        while (at && holds_protected.insert(*at).second) {
            const auto it = facts_.find(*at);
            at = it != facts_.end() && it->second.parent ? std::optional<u32>(static_cast<u32>(*it->second.parent))
                                                        : std::nullopt;
        }
    }
    std::vector<ActorId> kept;
    for (const ActorId root : roots) {
        if (holds_protected.contains(static_cast<u32>(root))) kept.push_back(root);
    }
    return kept;
}

std::optional<std::string> Validator::delete_refusal(std::span<const ActorId> roots) const {
    if (kept_by_delete(roots).empty()) return std::nullopt;
    return "The game needs this spawn point, so it can't be deleted. You can move it.";
}

Placement placement_of(const Actor& actor, const ImportPoses& import) {
    const auto it = import.find(static_cast<u64>(actor.nodeid));
    if (it == import.end()) return Placement::Added;
    // Bitwise, as the visibility stage compares: a pose put back exactly is the import's.
    return std::memcmp(&it->second, &actor.transform, sizeof(Trs)) == 0 ? Placement::AsImported : Placement::Moved;
}

u8 LayoutDelta::triggers() const noexcept {
    return static_cast<u8>((moved.empty() ? 0 : kStaleOnMove) | (added.empty() ? 0 : kStaleOnAdd)
                           | (deleted == 0 ? 0 : kStaleOnDelete));
}

LayoutDelta layout_delta(const Document& doc, const ImportPoses& import) {
    LayoutDelta delta;
    std::unordered_set<u64> present;
    present.reserve(doc.actors.size());
    for (const Actor& actor : doc.actors) {
        present.insert(static_cast<u64>(actor.nodeid));
        const Placement placement = placement_of(actor, import);
        if (placement == Placement::Moved) delta.moved.push_back(actor.id);
        else if (placement == Placement::Added) delta.added.push_back(actor.id);
    }
    std::sort(delta.moved.begin(), delta.moved.end());
    std::sort(delta.added.begin(), delta.added.end());
    for (const auto& [nodeid, pose] : import) delta.deleted += !present.contains(nodeid);
    return delta;
}

std::vector<StaleCarried> stale_carried(const CarriedSet& carried, const LayoutDelta& layout, const BakeDelta& bake,
                                        const CarriedRuleOf& rule_of) {
    std::vector<StaleCarried> out;
    const u8 layout_triggers = layout.triggers();
    for (const CarriedFile& file : carried.files) {
        const CarriedRule rule = rule_of(file.type_name);
        const bool baked_product = (rule.triggers & (kStaleOnLook | kStaleOnLighting)) != 0;
        bool stale = (rule.triggers & layout_triggers) != 0;
        if (bake.known && baked_product) {
            stale = rule.role == CarriedRole::Reflections ? bake.probes_stale : bake.lighting_stale;
        }
        if (stale) out.push_back({&file, rule.role});
    }
    return out;
}

namespace {

std::string_view role_name(CarriedRole role) {
    switch (role) {
        case CarriedRole::Lighting: return "lighting";
        case CarriedRole::Reflections: return "reflections";
        case CarriedRole::Navigation: return "bot navigation";
        case CarriedRole::Collision: return "collision";
        case CarriedRole::Visibility: return "visibility";
        case CarriedRole::Placement: return "object placement";
        case CarriedRole::ObjectSettings: return "object settings";
        case CarriedRole::None: break;
    }
    return "other level data";
}

std::string joined(const std::vector<std::string_view>& words) {
    std::string out;
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (i != 0) out += i + 1 == words.size() ? " and " : ", ";
        out += words[i];
    }
    return out;
}

std::string capitalized(std::string text) {
    if (!text.empty()) text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    return text;
}

}  // namespace

std::optional<ValidationIssue> carried_stale_issue(const CarriedSet& carried, const LayoutDelta& layout,
                                                   const BakeDelta& bake, const CarriedRuleOf& rule_of) {
    const std::vector<StaleCarried> stale = stale_carried(carried, layout, bake, rule_of);
    if (stale.empty()) return std::nullopt;

    std::set<CarriedRole> roles;
    std::vector<std::string> details;
    for (const StaleCarried& s : stale) {
        roles.insert(s.role);
        details.push_back(capitalized(std::string(role_name(s.role))) + ": " + s.file->type_name);
    }
    std::vector<std::string_view> named, press_bake, not_yet;
    for (CarriedRole role : roles) {
        named.push_back(role_name(role));
        const bool bakes = (role == CarriedRole::Lighting && bake.lighting_bakes)
                           || (role == CarriedRole::Reflections && bake.probes_bakes);
        (bakes ? press_bake : not_yet).push_back(role_name(role));
    }
    std::string fix;
    if (!press_bake.empty()) fix = "Press Finish lighting to update the " + joined(press_bake) + "; Play and Export do it too.";
    if (!not_yet.empty()) {
        if (!fix.empty()) fix += ' ';
        fix += capitalized(joined(not_yet)) + " can't be rebuilt by the editor yet.";
    }
    if (roles.contains(CarriedRole::ObjectSettings)) {
        fix += " Copies of objects lack their sound, UI and other settings (Export removes a deleted object's).";
    }

    std::vector<ActorId> actors = layout.moved;
    actors.insert(actors.end(), layout.added.begin(), layout.added.end());
    std::sort(actors.begin(), actors.end());
    if (actors.empty() && bake.known) actors = bake.changed;
    const bool plural = named.size() > 1 || roles.contains(CarriedRole::Reflections) || roles.contains(CarriedRole::ObjectSettings);
    std::string message = capitalized(joined(named)) + (plural ? " are out of date in game: they still come" : " is out of date in game: it still comes")
                          + " from the original level.";
    return ValidationIssue{Severity::Warning, "VAL.CARRIED.STALE", std::move(message), std::move(fix), std::move(actors),
                           std::move(details)};
}

std::optional<u32> spawn_range_start(u32 id) {
    switch (team_of_spawn(id, false)) {
        case SpawnTeam::Blue:
        case SpawnTeam::Orange:
        case SpawnTeam::Spectator:
        case SpawnTeam::Social:
        case SpawnTeam::Social4: return id - id % 100;
        case SpawnTeam::Protected:
        case SpawnTeam::Primary:
        case SpawnTeam::Unknown: return std::nullopt;
    }
    return std::nullopt;
}

}  // namespace echo::model
