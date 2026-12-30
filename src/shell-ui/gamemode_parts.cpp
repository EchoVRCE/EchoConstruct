#include <ui/gamemode_parts.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/skeleton_resource.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/place_tools.hpp>

#include <algorithm>
#include <cstdio>
#include <functional>
#include <mutex>
#include <variant>
#include <vector>

namespace echo::ui {

namespace {

bool g_without_event = false;
constexpr u32 kGlobalEnter = 0x80;   // SEventCD component_flags: the enter event goes to every loaded level

CsNameHash event_system() {
    static const CsNameHash system = codecs::system_of_type("CEventCRWin10");
    return system;
}

std::optional<FieldId> enter_event_field() {
    static const std::optional<FieldId> id = codecs::record_field_id(event_system(), "enterevent");
    return id;
}

CsNameHash script_system() {
    static const CsNameHash system = codecs::system_of_type("CScriptCRWin10");
    return system;
}

std::optional<FieldId> script_asset_field() {
    static const std::optional<FieldId> id = codecs::record_field_id(script_system(), "scriptasset");
    return id;
}

// Evidence: F16_C0B.md (the G3 census of every stock instance).
constexpr std::array kCarriedBodyKinds{
    CarriedBodyKind{"CR15BodyCRWin10", "Player body",
                    "The player's body rows: 12 stock rows of 312 bytes on the global levels (menu, multiplayer and "
                    "tutorial). 17 words name the body's animation sets and stay fixed (the bone data does not change); "
                    "the other 18 words are the animation component and the 17 clip names (all core). A body's look comes from catalog items and the model "
                    "swapper, not from these rows. Carried unchanged."},
    CarriedBodyKind{"CR15NetPlayerEquipmentCRWin10", "Player equipment",
                    "The player's equipment rows: 3 stock rows of 64 bytes on the global multiplayer level: weaponslot, "
                    "abilityslot and grenadeslot name gear from the game's gear table (mp_equipment: assault, heal, det "
                    "on every stock row), weaponarm is 1. Shown read only: the rows sit on the global level's player, "
                    "not on an object of this map. Carried unchanged."},
    CarriedBodyKind{"CR15NetBotCRWin10", "AI bots",
                    "The AI bots' rows on the global multiplayer level. Not decoded; carried unchanged."},
    CarriedBodyKind{"CR15NetBotAnimCRWin10", "AI bot animation",
                    "The AI bots' animation rows on the global multiplayer level. Not decoded; carried unchanged."},
};

}  // namespace

void set_land_zone_without_event_for_test(bool on) noexcept { g_without_event = on; }

std::string_view land_zone_event_name(LandZone z) noexcept {
    return z == LandZone::Arena ? "evt_entered_arena_land" : "evt_entered_combat_land";
}

Symbol64 land_zone_event(LandZone z) { return Symbol64{static_cast<u64>(rad_hash(land_zone_event_name(z)))}; }

std::string_view land_zone_object_name(LandZone z) noexcept {
    return z == LandZone::Arena ? "arena_land_zone" : "combat_land_zone";
}

std::string_view land_zone_label(LandZone z) noexcept {
    return z == LandZone::Arena ? "Add Arena Land Zone" : "Add Combat Land Zone";
}

Result<model::ComponentInstance> land_zone_component(LandZone z) {
    Result<model::ComponentInstance> volume = trigger_volume_component();
    if (!volume.has_value() || g_without_event) return volume;
    const std::optional<FieldId> id = enter_event_field();
    auto& fields = volume.value().fields;
    const auto held = id ? std::ranges::find_if(fields, [&](const auto& f) { return f.first == *id; }) : fields.end();
    if (held == fields.end()) {
        return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::string("UI.PLACE.NO_EVENT_CR"),
                                                  std::string("This editor build's CEventCR layout has no enter event."), {}, {}}};
    }
    held->second.v = land_zone_event(z);

    // The only listener runs on r14_glb_global_mp; without GlobalEnter the event stays in this map's level.
    static const std::optional<FieldId> flags_id = codecs::record_field_id(event_system(), "component_flags");
    const auto flags = flags_id ? std::ranges::find_if(fields, [&](const auto& f) { return f.first == *flags_id; }) : fields.end();
    u32* bits = flags != fields.end() ? std::get_if<u32>(&flags->second.v) : nullptr;
    if (bits == nullptr) {
        return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::string("UI.PLACE.NO_EVENT_CR"),
                                                  std::string("This editor build's CEventCR layout has no component flags."), {}, {}}};
    }
    *bits |= kGlobalEnter;
    return volume;
}

bool runs_arena_launcher(const model::ComponentInstance& c) {
    const std::optional<FieldId> id = script_asset_field();
    if (c.system != script_system() || !id) return false;
    for (const auto& [field, value] : c.fields) {
        if (field != *id) continue;
        u64 asset = 0;
        if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) asset = static_cast<u64>(*s);
        else if (const u64* u = std::get_if<u64>(&value.v)) asset = *u;
        return std::ranges::find(kArenaLauncherScripts, asset) != kArenaLauncherScripts.end();
    }
    return false;
}

std::span<const CarriedBodyKind> carried_body_kinds() noexcept { return kCarriedBodyKinds; }

BodySummary body_summary(const model::Document& doc, const model::CarriedSet& carried) {
    BodySummary out;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        bool arena = false, combat = false, launcher = false;
        for (const model::ComponentInstance& c : actor->components) {
            if (const std::optional<LandZone> zone = land_zone_of(c)) (*zone == LandZone::Arena ? arena : combat) = true;
            launcher = launcher || runs_arena_launcher(c);
        }
        if (arena) out.arena_land_zones.push_back(actor->id);
        if (combat) out.combat_land_zones.push_back(actor->id);
        if (launcher) out.launch_tubes.push_back(actor->id);
    }
    for (const CarriedBodyKind& kind : kCarriedBodyKinds) {
        const bool held = std::ranges::any_of(carried.files, [&](const model::CarriedFile& f) { return f.type_name == kind.type_name; });
        if (held) out.carried.push_back(&kind);
    }
    return out;
}

std::vector<BodyCountRow> body_count_rows(const BodySummary& summary) {
    return {{"arena_land_zones", "Arena land zones", summary.arena_land_zones},
            {"combat_land_zones", "Combat land zones", summary.combat_land_zones},
            {"launch_tubes", "Launch tube launchers", summary.launch_tubes}};
}

std::optional<LandZone> land_zone_of(const model::ComponentInstance& c) {
    const std::optional<FieldId> id = enter_event_field();
    if (c.system != event_system() || !id) return std::nullopt;
    for (const auto& [field, value] : c.fields) {
        if (field != *id) continue;
        const Symbol64* event = std::get_if<Symbol64>(&value.v);
        if (event == nullptr) return std::nullopt;
        for (const LandZone z : kLandZones) {
            if (static_cast<u64>(*event) == static_cast<u64>(land_zone_event(z))) return z;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

namespace {

std::string bind_pose_extent(std::span<const codecs::SkeletonTransform> pose) {
    if (pose.empty()) return "no joints";
    std::array<f32, 3> lo{pose[0].translation[0], pose[0].translation[1], pose[0].translation[2]};
    std::array<f32, 3> hi = lo;
    for (const codecs::SkeletonTransform& t : pose) {
        for (std::size_t k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], t.translation[k]);
            hi[k] = std::max(hi[k], t.translation[k]);
        }
    }
    char text[160];
    std::snprintf(text, sizeof text, "bind pose joints span x %.2f to %.2f, y %.2f to %.2f, z %.2f to %.2f m in model space", lo[0], hi[0], lo[1],
                  hi[1], lo[2], hi[2]);
    return text;
}

std::vector<SkeletonView> decode_level_skeletons(const model::CarriedSet& carried, const std::filesystem::path& corpus, const NameTable& names) {
    std::vector<SkeletonView> out;
    Result<std::shared_ptr<const importers::CorpusResources>> index = importers::CorpusResources::shared(corpus);
    if (!index.has_value()) return out;
    std::vector<u64> models;
    for (const auto& [model, key] : importers::listed_model_skeletons(carried, corpus)) models.push_back(model);
    std::ranges::sort(models);
    const u64 skeleton_type = static_cast<u64>(rad_hash("CSkeletonResourceWin10"));
    for (u64 model : models) {
        SkeletonView& v = out.emplace_back();
        v.model = model;
        v.name = display_symbol(names, model);
        const std::filesystem::path* path = index.value()->find(skeleton_type, model);
        if (path == nullptr) {
            v.why = "the corpus has no file for this skeleton";
            continue;
        }
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
        if (!bytes.has_value()) {
            v.why = "the skeleton file does not read";
            continue;
        }
        Result<codecs::SkeletonResource> skeleton = codecs::SkeletonResource::decode(bytes.value());
        if (!skeleton.has_value()) {
            v.why = "the skeleton does not decode: " + (skeleton.diagnostics().empty() ? std::string("no reason given") : skeleton.diagnostics().front().message);
            continue;
        }
        for (const codecs::SkeletonJoint& j : skeleton.value().joints()) v.joints.push_back({display_symbol(names, j.name), j.parent});
        const std::vector<codecs::SkeletonTransform> pose = skeleton.value().model_space_bind_pose();
        v.bind_pose = bind_pose_extent(pose);
    }
    return out;
}

}  // namespace

std::vector<SkeletonView> level_skeletons(const model::CarriedSet& carried, const std::filesystem::path& corpus, const NameTable& names) {
    // Decoding every skeleton per frame or per field read would be slow; the load list changes only when a level opens.
    static std::mutex                guard;
    static u64                       signature = 0;
    static std::vector<SkeletonView> cached;
    u64 now = std::hash<std::string>{}(echo::path_utf8(corpus));
    for (const model::CarriedFile& f : carried.files) now = (now * 1099511628211ull) ^ (static_cast<u64>(f.type) + static_cast<u64>(f.name));
    std::lock_guard lock(guard);
    if (now != signature) {
        cached    = decode_level_skeletons(carried, corpus, names);
        signature = now;
    }
    return cached;
}

std::string skeleton_joint_list(const SkeletonView& v) {
    std::string out;
    for (std::size_t i = 0; i < v.joints.size(); ++i) {
        out += (out.empty() ? "" : ", ") + std::to_string(i) + " " + v.joints[i].name;
        if (v.joints[i].parent >= 0) out += "<" + std::to_string(v.joints[i].parent);
    }
    return out;
}

}  // namespace echo::ui
