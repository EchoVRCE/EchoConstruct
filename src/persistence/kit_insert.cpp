// Author_add_kit, place_kit_spawns, author_alias.
// The compound's scene-row line is frozen (§4.2): it calls kit_scene_rows_step (K3b's file) once and appends
// every returned sub-command; it never builds scene rows itself.
#include <echo/persistence/mode_checklist.hpp>
#include <echo/persistence/kit_insert.hpp>

#include <echo/codecs/zone_frames.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/kit_level_facts.hpp>
#include <echo/persistence/level_settings.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/persistence/scene_rows.hpp>
#include <echo/persistence/stock_scripts.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo::persist {
namespace {

using model::gameplay::SpawnKind;
using model::gameplay::Team;

template <class T>
Result<T> refuse(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}}});
}
template <class T, class U>
Result<T> forward(const Result<U>& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

Diagnostic about(Severity severity, std::string code, std::string message, u64 id, foundation::IdKind kind) {
    Diagnostic d{severity, std::move(code), std::move(message), foundation::id_name(id, kind), {}};
    d.subject_id = id;
    d.subject_kind = kind;
    return d;
}
template <class T>
Result<T> refuse_about(std::string code, std::string message, u64 id, foundation::IdKind kind) {
    return Result<T>(std::vector<Diagnostic>{about(Severity::Blocking, std::move(code), std::move(message), id, kind)});
}
// A kit diagnostic keeps the kit's key as its handle.
Diagnostic kit_diagnostic(Severity severity, std::string code, std::string message, std::string kit_key) {
    Diagnostic d{severity, std::move(code), std::move(message), std::move(kit_key), {}};
    d.subject_kind = foundation::IdKind::Kit;
    return d;
}
template <class T>
Result<T> refuse_kit(std::string code, std::string message, std::string kit_key) {
    return Result<T>(std::vector<Diagnostic>{kit_diagnostic(Severity::Blocking, std::move(code), std::move(message), std::move(kit_key))});
}

// Most of a set's objects have no name anywhere, and "unnamed actor" tells a map maker nothing.
std::string actor_called(u64 nodeid) {
    std::string name = foundation::id_name(nodeid, foundation::IdKind::Actor);
    return name.starts_with("unnamed ") ? std::string("an object of this set") : name;
}
std::string script_called(u64 asset) { return foundation::id_name(asset, foundation::IdKind::Script); }
std::string kit_called(std::string_view key, const kits::Kit* known = nullptr) {
    const std::optional<persistence::KitKey> parsed = persistence::parse_kit_key(key);
    return parsed ? persistence::kit_shown_name(*parsed, known) : std::string(key);
}
std::string kit_called(const kits::Kit& kit) { return kit_called(kit.key, &kit); }

// Each of these brings the script that runs the combat round, and a map runs one round. Named as the Library names them.
constexpr std::pair<std::string_view, std::string_view> kObjectiveKits[] = {{"combat_capture_point", "Capture point"}, {"combat_payload", "Payload"}};

std::string other_match_message(const kits::Kit& kit, const model::Document& target) {
    const auto other = std::ranges::find_if(kObjectiveKits, [&](const auto& objective) {
        return objective.first != kit.key && std::ranges::find(target.level.kits, objective.first, &model::KitInstance::key) != target.level.kits.end();
    });
    const std::string wanted = kit_called(kit);
    if (other == std::end(kObjectiveKits))
        return "This map already has the rules of another kind of match, and a map can have only one. Make a new map for " + wanted + ".";
    const std::string held(other->second);
    return "This map already has " + held + ". " + held + " and " + wanted + " each bring the rules for the round, and a map can have only one. Undo adding "
           + held + " first, or make a new map for " + wanted + ".";
}

// The V1 minimum a team needs before a taken kit spawn id is renumbered rather than skipped
// (validate.cpp: 5 per arena team, 1 spectator; a lobby needs one social spawn).
std::size_t team_minimum(Team team) {
    switch (team) {
        case Team::Blue: case Team::Orange: return 5;
        case Team::Spectator: case Team::Social: return 1;
        case Team::Other: break;
    }
    return 0;
}

constexpr u32 kProtectedBlue = 10000;
constexpr u32 kProtectedOrange = 10100;
bool protected_id(u32 id) { return id == model::gameplay::kUnsetId || id == kProtectedBlue || id == kProtectedOrange; }

std::string_view type_name_of(CsNameHash system) { return kits::cr_type_name(system); }

// The export carries these rows' world volumes from the actor's reference pose (its CTransform init, which
// the copied rows keep at the source pose) to where it stands (assembler PlacementPoses). Moving them here as
// well would move them twice.
bool export_carries(std::string_view type) { return type == "CR15FlagBaseCRWin10"; }

bool identity_pose(const Trs& t) {
    constexpr f32 eps = 1e-5f;
    const auto zero = [&](f32 v) { return std::abs(v) < eps; };
    return zero(t.pos.x) && zero(t.pos.y) && zero(t.pos.z) && zero(t.rot.x) && zero(t.rot.y) && zero(t.rot.z)
        && zero(std::abs(t.rot.w) - 1.f) && zero(t.scale.x - 1.f) && zero(t.scale.y - 1.f) && zero(t.scale.z - 1.f);
}

}  // namespace

Result<std::unordered_map<u64, u64>> held_aliases(const model::Document& doc) {
    std::unordered_map<u64, u64> held;
    const model::Resource* state = codecs::table_state(doc, codecs::actor_table_emitter().type_name);
    const auto* body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return Result<std::unordered_map<u64, u64>>(std::move(held));
    Result<codecs::ActorTable> table = codecs::actor_table_state_from_body(*body);
    if (!table.has_value()) return forward<std::unordered_map<u64, u64>>(table);
    for (const codecs::ActorAlias& a : table.value().aliases) held.emplace(static_cast<u64>(a.alias), static_cast<u64>(a.target));
    return Result<std::unordered_map<u64, u64>>(std::move(held));
}

namespace {

// Tables whose row puts something in the world: a member owning one moves with the kit whatever its root's
// role (design pose ruling). Rules and mode hosts own none of them and stay level-anchored.
bool spatial_table(std::string_view type) {
    static const std::unordered_set<std::string_view> kSpatial{
        "CR15SpawnPointCRWin10", "CEventCRWin10",         "CR15FlagBaseCRWin10",       "CPlatformCRWin10",
        "CBillboardCRWin10",     "CR15TouchInteractCRWin10", "CR15ButtonInteractCRWin10", "CR15NetTouchInteractCRWin10",
        "CCanvasUICRWin10",      "CSharedCanvasUICRWin10"};
    return kSpatial.contains(type);
}

enum class EntryMode : u8 { Keep, Arena, Combat, Social, Clash, Refuse };
// §10.5 entry matrix.
EntryMode entry(kits::KitMode kit, model::StoredMode target) {
    switch (kit) {
        case kits::KitMode::Any: return EntryMode::Keep;
        case kits::KitMode::Arena: return target == model::StoredMode::Combat ? EntryMode::Clash : EntryMode::Arena;
        case kits::KitMode::Combat: return target == model::StoredMode::Arena ? EntryMode::Clash : EntryMode::Combat;
        case kits::KitMode::Social: return target == model::StoredMode::Social ? EntryMode::Keep : EntryMode::Refuse;
    }
    return EntryMode::Refuse;
}

std::string_view mode_word(model::StoredMode m) {
    switch (m) {
        case model::StoredMode::Arena: return "arena";
        case model::StoredMode::Combat: return "combat";
        case model::StoredMode::Social: return "social";
        case model::StoredMode::Unset: break;
    }
    return "unset";
}

bool is_root(const kits::Why& why, kits::Role role) { return kits::root_role(why) == role; }

// The members that make a kit's own mode run. Under a level of the other mode the level's rules stay
// (one mode per level), so these are skipped like any other singleton the level already has.
bool mode_rules_member(const kits::Why& why) {
    return why.kind == kits::WhyKind::BalanceOwner || is_root(why, kits::Role::RulesActor) || is_root(why, kits::Role::ModeLogicHost)
           || is_root(why, kits::Role::BalanceOwner) || is_root(why, kits::Role::NetSettings);
}

// The roots whose pieces only play under the kit's own rules: the combat loadout terminals; the arena disc,
// goals and swap host.
bool mode_play_root(const kits::Why& why, kits::KitMode kit) {
    if (kit == kits::KitMode::Combat) return is_root(why, kits::Role::LoadoutTerminal);
    return is_root(why, kits::Role::Disc) || is_root(why, kits::Role::Goal) || is_root(why, kits::Role::SwapHost);
}

std::string joined(const std::vector<std::string>& items) {
    std::string out;
    for (const std::string& s : items) out += (out.empty() ? "" : ", ") + s;
    return out;
}

// What a map maker calls the pieces of this kind; empty for the parts that only belong to another piece.
std::string_view pieces_called(const kits::Why& why) {
    if (why.kind == kits::WhyKind::BalanceOwner) return "match rules";
    const std::optional<kits::Role> role = kits::root_role(why);
    if (!role) return {};
    switch (*role) {
        case kits::Role::Spawn: return "spawn points";
        case kits::Role::Goal: return "goals";
        case kits::Role::Disc: return "the disc";
        case kits::Role::EventZone: return "body zones";
        case kits::Role::Launcher: return "launch tubes";
        case kits::Role::CaptureVolume: return "a capture point";
        case kits::Role::Payload: return "a payload";
        case kits::Role::TrackPoint: case kits::Role::TrackMover: return "a payload track";
        case kits::Role::LoadoutTerminal: return "loadout terminals";
        case kits::Role::SoundHost: return "sounds";
        case kits::Role::ScriptHost: return "scripts";
        case kits::Role::GunPool: return "weapons";
        case kits::Role::SpectatorCamera: return "a spectator camera";
        case kits::Role::RulesActor: case kits::Role::NetSettings: case kits::Role::ModeLogicHost:
        case kits::Role::SwapHost: case kits::Role::BalanceOwner: return "match rules";
    }
    return {};
}

std::string already_has_message(const std::vector<std::string>& present) {
    std::string named;
    for (std::size_t i = 0; i < present.size(); ++i) named += (i == 0 ? "" : i + 1 == present.size() ? " and " : ", ") + present[i];
    return "This map already has " + (named.empty() ? "some of these pieces" : named)
           + ". What is there stays as it is when you add only what is missing.";
}

std::string spawn_set_name(SpawnKind kind, Team team) {
    const std::string side(model::gameplay::team_name(team));
    switch (kind) {
        case SpawnKind::Team: return side + " team spawn points";
        case SpawnKind::Primary: return "primary spawn point";
        case SpawnKind::Protected: return side + " protected spawn points";
        case SpawnKind::Other: break;
    }
    return side + " spawn points";
}

// Missing only can add nothing while the level lacks pieces of the kit: a role the level still fills (one of
// several Blue spawns deleted) keeps the kit's members of that role out, so say which roles and what brings a
// piece back instead of claiming the kit's whole content is present.
std::string nothing_to_add_message(const std::string& kit_name, const std::vector<KitSkip>& skipped, const std::vector<std::string>& held_roles) {
    std::vector<const KitSkip*> others;
    bool some_present = false;
    for (const KitSkip& s : skipped) {
        if (s.code == "KIT.ALREADY_HAS" || s.code == "KIT.BALANCE_PRESENT" || s.code == "KIT.ALIAS_HELD") some_present = true;
        else if (s.code != "KIT.ROLE_HELD") others.push_back(&s);
    }
    if (held_roles.empty() && others.empty()) return "Everything the " + kit_name + " kit holds is already in this level.";
    std::string text = "The " + kit_name + " kit adds nothing here.";
    if (!held_roles.empty()) {
        const bool spawns = std::ranges::any_of(held_roles, [](const std::string& r) { return r.find("spawn point") != std::string::npos; });
        const bool counted = std::ranges::any_of(held_roles, [](const std::string& r) { return r.find("spawn point") == std::string::npos; });
        text += " This level already has its own " + joined(held_roles) + ", so the kit's are left out: Missing only adds";
        if (spawns) text += " spawn points only where the level has none of that kind and team";
        if (spawns && counted) text += ", and";
        if (counted) text += " a role's pieces only while the level has fewer than its game mode needs";
        text += ".";
    }
    constexpr std::size_t kListed = 3;
    for (std::size_t i = 0; i < others.size() && i < kListed; ++i) text += " " + others[i]->sentence;
    if (others.size() > kListed) text += " " + std::to_string(others.size() - kListed) + " more pieces are left out likewise.";
    if (some_present) text += " The rest of the kit is already in this level.";
    if (!held_roles.empty()) text += " Undo puts back a piece you just deleted.";
    return text;
}

// script::kNoActor (K4): the null actor a script actordata row may name.
constexpr u64 kNoActor = ~0ull;

std::unordered_set<const model::FieldValue*> script_actor_params(const model::ComponentInstance& c) {
    std::unordered_set<const model::FieldValue*> out;
    Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(c.system, "actordata", "actor_name");
    if (!ref.has_value()) return out;
    for (const model::FieldValue* v : model::NestedAccess::read(c, ref.value())) out.insert(v);
    return out;
}

bool same_value(const model::FieldValue& a, const model::FieldValue& b) {
    if (a.kind != b.kind || a.v.index() != b.v.index()) return false;
    return std::visit(
        [&](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            const T& y = std::get<T>(b.v);
            if constexpr (std::is_same_v<T, std::vector<u8>>) return x == y;
            else return std::memcmp(&x, &y, sizeof x) == 0;
        },
        a.v);
}

std::optional<u64> held_u64(const model::FieldValue& value) {
    if (const auto* sym = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw;
    return std::nullopt;
}

void set_u64(model::FieldValue& value, u64 v) {
    if (std::holds_alternative<Symbol64>(value.v)) value.v = static_cast<Symbol64>(v);
    else value.v = v;
}

// Counts the row by what it reads afterwards, so the tally cannot report a null it never wrote.
std::size_t null_script_ref(model::FieldValue& value) {
    set_u64(value, kNoActor);
    return held_u64(value) == kNoActor ? 1 : 0;
}

// The frames rule's "parent" is the CTransform parentxf, not the actor-table parent: 168 of 216 stock
// CPlatform owners sit under an actor parent and none has a parentxf (their begin/end are world points).
bool has_transform_parent(const model::Actor& a) {
    for (const model::ComponentInstance& c : a.components) {
        if (type_name_of(c.system) != "CTransformCRWin10") continue;
        Result<model::FieldRef> ref = model::FieldAccess::resolve(c.system, "parentxf_nodeid");
        if (!ref.has_value()) return false;
        const model::FieldValue* v = model::FieldAccess::read(c, ref.value());
        const std::optional<u64> parent = v != nullptr ? held_u64(*v) : std::nullopt;
        return parent.has_value() && *parent != 0 && *parent != kNoActor;
    }
    return false;
}

std::string_view stored_local(const model::Actor& a) {
    std::string_view name = a.name;
    if (const std::size_t slash = name.find_last_of('/'); slash != std::string_view::npos) name.remove_prefix(slash + 1);
    return name;
}

// The name a person reads for a piece: a minted copy's real name, else its local name, else its id's name.
std::string shown_local(const model::Actor& a) {
    if (const persistence::ShownActorName shown = persistence::shown_actor_view(a.name); shown.minted()) return std::string(shown.view());
    const std::string_view local = stored_local(a);
    return local.empty() ? actor_called(static_cast<u64>(a.nodeid)) : std::string(local);
}

void name_subject(Diagnostic& d, const model::Actor& a) {
    d.subject = shown_local(a);
    d.subject_id = static_cast<u64>(a.nodeid);
    d.subject_kind = foundation::IdKind::Actor;
}

persistence::MintedName minted_of(std::string_view kit_key, const model::Actor& a, u32 counter, std::string_view map_name) {
    persistence::MintedName m;
    m.map = std::string(map_name);
    m.kit = persistence::parse_kit_key(kit_key).value_or(persistence::KitKey{persistence::KitKey::Stock::None, 0, std::string(kit_key)});
    if (const std::string_view local = stored_local(a); local.empty()) {
        m.member_nodeid = static_cast<u64>(a.nodeid);
    } else {
        m.member_local = std::string(local);
    }
    m.counter = counter;
    return m;
}

// A Mint member's name: keys::map_scoped(map, "kit/<key>/<local>"), "_(<n>)" from the second instance on.
Result<std::string> minted_name(std::string_view key, const model::Actor& a, u32 counter, std::string_view map_name) {
    return persistence::minted_identity(minted_of(key, a, counter, map_name));
}

// The member a "ref:<nodeid>.<field>" why points from.
std::optional<u64> ref_from(const kits::Why& why) {
    if (why.kind != kits::WhyKind::Ref) return std::nullopt;
    return why.from;
}

// A mode-rules member's why (balance-owner or a root:<role>, mode_rules_member), as the kit file spells it.
std::string rules_why_text(const kits::Why& why) {
    if (why.kind == kits::WhyKind::BalanceOwner) return "balance-owner";
    return "root:" + std::string(kits::role_token(why.role));
}

std::optional<std::string> read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

}  // namespace

Status kit_frames_known(std::span<const model::Actor* const> members, std::span<const kits::FrameRow> frames) {
    // A quarter turn and a step: a placement that moves every world-frame value, as an add anywhere does.
    const KitPlacement away{Quat{0.f, 0.70710678f, 0.f, 0.70710678f}, Vec3{1.f, 0.f, 1.f}};
    for (const model::Actor* a : members) {
        const bool transform_parented = has_transform_parent(*a);
        for (const model::ComponentInstance& c : a->components) {
            if (c.system == codecs::actor_extras_system()) continue;
            model::ComponentInstance probe = c;
            Status s = apply_kit_frames(probe, frames, away, transform_parented, false);
            if (s.ok()) continue;
            std::vector<Diagnostic> d(s.diagnostics().begin(), s.diagnostics().end());
            for (Diagnostic& x : d) name_subject(x, *a);
            return Status(std::move(d));
        }
    }
    return {};
}

Result<KitData> read_kit_data(const std::filesystem::path& kits_dir) {
    KitData data;
    const std::optional<std::string> frames = read_text(kits_dir / "frames.tsv");
    if (!frames) return refuse<KitData>("KIT.DATA.MISSING", "The kits folder has no frames.tsv.", echo::path_utf8(kits_dir / "frames.tsv"));
    Result<std::vector<kits::FrameRow>> rows = kits::parse_frames(*frames);
    if (!rows.has_value()) return forward<KitData>(rows);
    data.frames = std::move(rows.value());
    const std::optional<std::string> singletons = read_text(kits_dir / "singletons.tsv");
    if (!singletons) return refuse<KitData>("KIT.DATA.MISSING", "The kits folder has no singletons.tsv.", echo::path_utf8(kits_dir / "singletons.tsv"));
    Result<std::vector<std::string>> types = kits::parse_singletons(*singletons);
    if (!types.has_value()) return forward<KitData>(types);
    data.singletons = std::move(types.value());
    if (Result<ModeChecklist> modes = load_mode_checklist(kits_dir); modes.has_value()) data.map_settings_levels = modes.value().kit_sources;
    return Result<KitData>(std::move(data));
}

Result<std::vector<SpawnDecision>> place_kit_spawns(const model::Document& target, std::span<const KitSpawn> spawns,
                                                    std::span<const u32> parent_provided_ids) {
    const model::gameplay::Gameplay level = model::gameplay::read_gameplay(target);
    std::unordered_set<u32> used = model::gameplay::spawn_ids(target);
    std::map<Team, std::size_t> have;
    for (const model::gameplay::Spawn& s : level.spawns) {
        if (s.kind == SpawnKind::Team) ++have[s.team];
    }
    for (const u32 id : parent_provided_ids) {
        if (id < 400 && id % model::gameplay::kTeamStride < model::gameplay::kSlotsPerTeam) {
            ++have[static_cast<Team>(id / model::gameplay::kTeamStride)];
        }
    }
    const auto free_slot = [&](Team team) -> std::optional<u32> {
        if (team == Team::Other) return std::nullopt;
        for (u32 slot = 0; slot < model::gameplay::kSlotsPerTeam; ++slot) {
            const u32 id = model::gameplay::spawn_id(team, slot);
            if (!used.contains(id)) return id;
        }
        return std::nullopt;
    };

    std::vector<SpawnDecision> out;
    out.reserve(spawns.size());
    for (const KitSpawn& s : spawns) {
        SpawnDecision d;
        d.source_nodeid = s.source_nodeid;
        const Team team = static_cast<Team>(s.team);
        const bool team_series = s.stock_id < 400 && s.stock_id % model::gameplay::kTeamStride < model::gameplay::kSlotsPerTeam;
        if (!used.contains(s.stock_id)) {
            d.action = SpawnDecision::Action::KeepId;
            d.id = s.stock_id;
            d.reason = "its stock id is free";
        } else if (protected_id(s.stock_id)) {
            d.reason = "spawn " + std::to_string(s.stock_id) + " is present and is never renumbered";
        } else if (team_series && have[team] < team_minimum(team)) {
            if (const std::optional<u32> id = free_slot(team)) {
                d.action = SpawnDecision::Action::Renumber;
                d.id = *id;
                d.reason = "id " + std::to_string(s.stock_id) + " is taken and the team is below its minimum";
            } else {
                d.reason = "every slot of the team is taken";
            }
        } else {
            d.reason = "id " + std::to_string(s.stock_id) + " is taken and the team has enough spawn points";
        }
        if (d.action != SpawnDecision::Action::Skip) {
            used.insert(d.id);
            if (team_series) ++have[team];
        }
        out.push_back(std::move(d));
    }
    return Result<std::vector<SpawnDecision>>(std::move(out));
}

Result<AuthoredCommand> author_alias(const model::Document& doc, u64 alias, u64 target_nodeid) {
    if (model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(target_nodeid)) == nullptr) {
        return refuse_about<AuthoredCommand>("KIT.ALIAS.NO_TARGET", "The alias names an object this level does not hold.", target_nodeid,
                                             foundation::IdKind::Actor);
    }
    const std::pair<u64, u64> pair{alias, target_nodeid};
    return author_insert_kit_actors(doc, {}, {}, "Add alias " + actor_called(alias), std::span(&pair, 1));
}

namespace {

struct MintedCopies {
    std::unordered_map<u64, u64> latest;      // Mint member -> its copy from the latest instance the level holds one of
    std::unordered_map<u64, u64> member_of;   // copy -> the member it was minted from
};

// The copies of a kit's Mint members that instances 1..latest minted and the level still holds. A payload kit renames
// the map's export after the kits before it, and its own pieces, were minted under the old name, so a copy is also
// found by its name without the map prefix when exactly one actor has it.
Result<MintedCopies> minted_copies(const model::Document& target, std::string_view kit_key, std::span<const kits::Member> members,
                                   const std::unordered_map<u64, const model::Actor*>& in_source, u32 latest,
                                   std::string_view map_name) {
    std::unordered_set<u64> held;
    std::unordered_map<std::string_view, std::optional<u64>> by_unscoped_name;
    for (const model::Actor& a : target.actors) {
        held.insert(static_cast<u64>(a.nodeid));
        const std::string_view name = a.name;
        const std::size_t slash = name.find('/');
        if (slash == std::string_view::npos || !name.substr(slash + 1).starts_with("kit/")) continue;
        const auto [it, fresh] = by_unscoped_name.try_emplace(name.substr(slash + 1), static_cast<u64>(a.nodeid));
        if (!fresh) it->second.reset();
    }
    MintedCopies out;
    for (const kits::Member& m : members) {
        const auto from = in_source.find(m.nodeid);
        if (m.naming != kits::Naming::Mint || from == in_source.end()) continue;
        for (u32 c = latest; c >= 1; --c) {
            Result<std::string> scoped = minted_name(kit_key, *from->second, c, map_name);
            if (!scoped.has_value()) return forward<MintedCopies>(scoped);
            std::optional<u64> copy;
            if (const u64 piece = static_cast<u64>(rad_hash(scoped.value())); held.contains(piece)) {
                copy = piece;
            } else if (const auto named = by_unscoped_name.find(minted_name(kit_key, *from->second, c, {}).value());
                       named != by_unscoped_name.end() && named->second) {
                copy = *named->second;
            }
            if (!copy) continue;
            out.latest.try_emplace(m.nodeid, *copy);
            out.member_of.try_emplace(*copy, m.nodeid);
        }
    }
    return Result<MintedCopies>(std::move(out));
}

}  // namespace

Result<std::optional<AuthoredCommand>> author_follow_minted_members(const model::Document& target, std::span<const kits::Kit> kits,
                                                                     std::span<const model::Document* const> sources) {
    std::unordered_set<u64> held;
    for (const model::Actor& a : target.actors) held.insert(static_cast<u64>(a.nodeid));
    std::unordered_map<u64, u64> minted_as;
    for (std::size_t k = 0; k < kits.size() && k < sources.size(); ++k) {
        const kits::Kit& kit = kits[k];
        std::unordered_map<u64, const model::Actor*> in_source;
        for (const model::Actor& a : sources[k]->actors) in_source.emplace(static_cast<u64>(a.nodeid), &a);
        const u32 instances = static_cast<u32>(std::ranges::count(target.level.kits, kit.key, &model::KitInstance::key));
        Result<MintedCopies> copies = minted_copies(target, kit.key, kit.members, in_source, std::max<u32>(instances, 1), target.export_name);
        if (!copies.has_value()) return forward<std::optional<AuthoredCommand>>(copies);
        for (const auto& [member, copy] : copies.value().latest) {
            if (!held.contains(member)) minted_as.emplace(member, copy);
        }
    }
    std::vector<AuthoredCommand> parts;
    for (const model::Actor& a : target.actors) {
        for (const model::ComponentInstance& c : a.components) {
            const std::unordered_set<const model::FieldValue*> params = script_actor_params(c);
            for (const auto& [field, value] : c.fields) {
                const std::optional<u64> v = params.contains(&value) ? held_u64(value) : std::nullopt;
                const auto to = v ? minted_as.find(*v) : minted_as.end();
                if (to == minted_as.end()) continue;
                model::FieldValue next = value;
                set_u64(next, to->second);
                Result<AuthoredCommand> part = author_set_field(a.id, a.nodeid, c.system, c.instance_name, field, next, value,
                                                                "Follow " + actor_called(*v) + " to its kit piece");
                if (!part.has_value()) return forward<std::optional<AuthoredCommand>>(part);
                parts.push_back(std::move(part.value()));
            }
        }
    }
    if (parts.empty()) return Result<std::optional<AuthoredCommand>>(std::optional<AuthoredCommand>{});
    Result<AuthoredCommand> whole = author_compound(std::move(parts), "Point scripts at the kits' renamed pieces");
    if (!whole.has_value()) return forward<std::optional<AuthoredCommand>>(whole);
    return Result<std::optional<AuthoredCommand>>(std::optional<AuthoredCommand>(std::move(whole.value())));
}

namespace {

// What a level already holds, for deciding which of a kit's members it has.
struct TargetHolds {
    std::unordered_set<u64> nodeids;
    std::unordered_map<std::string, std::vector<u64>> identity;
    explicit TargetHolds(const model::Document& target) {
        for (const model::Actor& a : target.actors) {
            nodeids.insert(static_cast<u64>(a.nodeid));
            if (std::optional<std::string> id = model::gameplay_identity(a)) identity[*id].push_back(static_cast<u64>(a.nodeid));
        }
    }
};

// The level's piece standing for kit member `m` (source actor `a`): the one actor holding its gameplay
// identity, else the actor under its source nodeid (a stock level holds its own kits' members as they are).
// The one presence rule: Missing only leaves out exactly the members this finds (plus a Mint member's copy
// an earlier instance of the kit made), and a required kit is present by content when it finds every member.
struct HeldPiece {
    u64  nodeid{};
    bool by_identity{};
};
std::optional<HeldPiece> held_piece(const TargetHolds& holds, const kits::Member& m, const model::Actor& a) {
    const std::optional<std::string> identity = m.identity ? m.identity : model::gameplay_identity(a);
    if (identity) {
        const auto it = holds.identity.find(*identity);
        if (it != holds.identity.end() && it->second.size() == 1) return HeldPiece{it->second.front(), true};
    }
    if (holds.nodeids.contains(m.nodeid)) return HeldPiece{m.nodeid, false};
    return std::nullopt;
}

// required_kit_at's content test, for a level that holds a kit's content without a record of adding it (the
// kit's own source level): every balance owner and every member held. A balance owner alone is not enough:
// the social lobby holds combat_weapons' owner but no guns.
bool content_present(const model::Document& target, const kits::Kit& kit, const model::Document& source) {
    const TargetHolds holds(target);
    bool judged = false;
    for (const kits::BalanceOwner& b : kit.balance_owners) {
        if (!holds.nodeids.contains(b.nodeid)) return false;
        judged = true;
    }
    for (const kits::Member& m : kit.members) {
        const auto a = std::ranges::find(source.actors, static_cast<ActorNameHash>(m.nodeid), &model::Actor::nodeid);
        if (a == source.actors.end() || !held_piece(holds, m, *a)) return false;
        judged = true;
    }
    return judged;
}

}  // namespace

namespace {

// Two placements of one kit agree when they put its anchor within 5 cm of one spot, turned within a degree:
// the pieces of one rigidly placed kit, after an exported level's floats; a piece the user nudged does not.
bool same_placement(const Trs& a, const Trs& b) {
    const Vec3 d{a.pos.x - b.pos.x, a.pos.y - b.pos.y, a.pos.z - b.pos.z};
    const f32  dot = a.rot.x * b.rot.x + a.rot.y * b.rot.y + a.rot.z * b.rot.z + a.rot.w * b.rot.w;
    return d.x * d.x + d.y * d.y + d.z * d.z < 0.05f * 0.05f && std::abs(dot) > 0.99996f;
}

std::string called(const model::Actor& a) {
    std::optional<std::string> identity = model::gameplay_identity(a);
    return identity ? std::move(*identity) : shown_local(a);
}

std::string listed(const std::vector<const model::Actor*>& actors) {
    std::string out;
    for (std::size_t i = 0; i < actors.size(); ++i) {
        if (i > 0) out += i + 1 == actors.size() ? " and " : ", ";
        out += called(*actors[i]);
    }
    return out;
}

// Whether a kept piece names a zone of the kit that is not in the level. Every combat blank keeps Dyson's capture
// volume that way: scripts of the match name the object, and its zone stays behind.
bool lacks_its_zone(const model::Document& target, const kits::Kit& kit, const model::Actor& piece, const std::unordered_set<u64>& co_loaded) {
    std::vector<u64> named;
    for (const model::ComponentInstance& c : piece.components) {
        for (const auto& [field, value] : c.fields) {
            const std::optional<u64> v = held_u64(value);
            if (v && std::ranges::find(kit.root_shapes, *v) != kit.root_shapes.end() && !co_loaded.contains(*v)) named.push_back(*v);
        }
    }
    if (named.empty()) return false;
    const Result<codecs::ShapeSet> shapes = codecs::compose_shape_set(target);
    if (!shapes.has_value()) return false;
    return std::ranges::any_of(named, [&](u64 key) { return std::ranges::find(shapes.value().shapes, key, &codecs::ShapeRef::key) == shapes.value().shapes.end(); });
}

}  // namespace

Result<std::unordered_map<u64, ActorNameHash>> held_members(const model::Document& target, const kits::Kit& kit, const model::Document& source) {
    std::unordered_map<u64, const model::Actor*> held;
    for (const model::Actor& a : target.actors) held.emplace(static_cast<u64>(a.nodeid), &a);
    std::unordered_map<u64, const model::Actor*> in_source;
    for (const model::Actor& a : source.actors) in_source.emplace(static_cast<u64>(a.nodeid), &a);
    const u32 instances = static_cast<u32>(std::ranges::count(target.level.kits, kit.key, &model::KitInstance::key));
    Result<MintedCopies> copies = minted_copies(target, kit.key, kit.members, in_source, std::max<u32>(instances, 1), target.export_name);
    if (!copies.has_value()) return forward<std::unordered_map<u64, ActorNameHash>>(copies);
    std::unordered_map<u64, ActorNameHash> out;
    for (const kits::Member& m : kit.members) {
        if (const auto there = held.find(m.nodeid); there != held.end()) {
            out.emplace(m.nodeid, there->second->nodeid);
        } else if (const auto copy = copies.value().latest.find(m.nodeid); copy != copies.value().latest.end()) {
            out.emplace(m.nodeid, static_cast<ActorNameHash>(copy->second));
        }
    }
    return out;
}

Result<std::optional<Trs>> held_content_at(const model::Document& target, const kits::Kit& kit, const model::Document& source) {
    std::unordered_map<u64, const model::Actor*> held;
    for (const model::Actor& a : target.actors) held.emplace(static_cast<u64>(a.nodeid), &a);
    std::unordered_map<u64, const model::Actor*> in_source;
    for (const model::Actor& a : source.actors) in_source.emplace(static_cast<u64>(a.nodeid), &a);
    const u32 instances = static_cast<u32>(std::ranges::count(target.level.kits, kit.key, &model::KitInstance::key));
    Result<MintedCopies> copies = minted_copies(target, kit.key, kit.members, in_source, std::max<u32>(instances, 1), target.export_name);
    if (!copies.has_value()) return forward<std::optional<Trs>>(copies);
    // The level's piece for a member: the actor under its source nodeid, else the latest instance's minted copy.
    const auto piece_of = [&](const kits::Member& m) -> const model::Actor* {
        if (const auto there = held.find(m.nodeid); there != held.end()) return there->second;
        const auto copy = copies.value().latest.find(m.nodeid);
        return copy == copies.value().latest.end() ? nullptr : held.at(copy->second);
    };
    std::vector<std::pair<const model::Actor*, Trs>> votes;   // each held parentless Placed member's placement of the kit
    for (const kits::Member& m : kit.members) {
        if (m.pose != kits::Pose::Placed) continue;
        const auto from = in_source.find(m.nodeid);
        if (from == in_source.end() || from->second->parent) continue;
        const model::Actor* there = piece_of(m);
        if (there == nullptr || there->parent || lacks_its_zone(target, kit, *there, {})) continue;
        const KitPlacement moved = kit_placement(from->second->transform, there->transform);
        Trs placed = kit.anchor;
        placed.pos = place_point(moved, kit.anchor.pos);
        placed.rot = place_rotation(moved, kit.anchor.rot);
        votes.emplace_back(there, placed);
    }
    if (votes.empty()) {
        std::optional<Trs> at;
        for (const model::KitInstance& instance : target.level.kits) {
            if (instance.key == kit.key) at = instance.at;
        }
        return Result<std::optional<Trs>>(at);
    }
    std::size_t best = 0, best_agree = 0;
    for (std::size_t i = 0; i < votes.size(); ++i) {
        const std::size_t agree = static_cast<std::size_t>(
            std::ranges::count_if(votes, [&](const auto& v) { return same_placement(votes[i].second, v.second); }));
        if (agree > best_agree) best = i, best_agree = agree;
    }
    if (2 * best_agree > votes.size()) return Result<std::optional<Trs>>(std::optional<Trs>(votes[best].second));
    std::vector<const model::Actor*> together, apart;
    for (const auto& [actor, placed] : votes) (same_placement(votes[best].second, placed) ? together : apart).push_back(actor);
    return refuse_about<std::optional<Trs>>(
        "KIT.CONTENT_MOVED", "In this level, " + listed(apart) + " no longer stand" + (apart.size() == 1 ? "s" : "") + " where the "
        + kit_called(kit) + " kit has " + (apart.size() == 1 ? "it" : "them") + " beside " + listed(together) + ", and no clear majority of the "
        "kit's pieces agree, so it cannot tell where the missing pieces belong. Move " + (apart.size() == 1 ? "it" : "them")
        + " back where " + (apart.size() == 1 ? "it" : "they") + " stood (Undo puts back a move you just made), then add the kit again.",
        static_cast<u64>(apart.front()->nodeid), foundation::IdKind::Actor);
}

Result<std::optional<Trs>> required_kit_at(const model::Document& target, const kits::Kit& required, const model::Document& source) {
    for (auto it = target.level.kits.rbegin(); it != target.level.kits.rend(); ++it) {
        if (it->key == required.key) return Result<std::optional<Trs>>(std::optional<Trs>(it->at));
    }
    if (!content_present(target, required, source)) return Result<std::optional<Trs>>(std::optional<Trs>());
    Result<std::optional<Trs>> at = held_content_at(target, required, source);
    if (at.has_value() && !at.value()) return Result<std::optional<Trs>>(std::optional<Trs>(required.anchor));
    return at;
}

Result<KitPlan> author_add_kit(const model::Document& target, const kits::Kit& kit, const model::Document& source,
                               const Trs& at, KitFill fill, std::string_view map_name, std::string_view current_parent,
                               const KitData& data) {
    const std::string label = "Add " + kit_called(kit);
    KitPlan plan;

    model::StoredMode mode = target.level.mode;
    if (mode == model::StoredMode::Unset) {
        std::vector<std::string> levels = data.map_settings_levels;
        levels.emplace_back(map_name);
        mode = level_mode(target, levels);
    }
    model::StoredMode settled_mode = target.level.mode;
    const EntryMode entry_mode = entry(kit.mode, mode);
    const bool clash = entry_mode == EntryMode::Clash;
    const std::string level_mode(mode_word(mode));
    const std::string kit_mode(kit.mode == kits::KitMode::Arena ? "arena" : "combat");
    switch (entry_mode) {
        case EntryMode::Refuse:
            return refuse_kit<KitPlan>("KIT.MODE_CLASH", kit_called(kit) + " works only in a lobby. This map is for matches, so nothing was added.", kit.key);
        // The level keeps its mode. An inferred one is written down, so the kit's goals or rules cannot flip it.
        case EntryMode::Clash: settled_mode = mode; break;
        case EntryMode::Arena: settled_mode = model::StoredMode::Arena; break;
        case EntryMode::Combat: settled_mode = model::StoredMode::Combat; break;
        case EntryMode::Social: settled_mode = model::StoredMode::Social; break;
        case EntryMode::Keep: break;
    }
    for (const std::string& required : kit.requires_kits) {
        bool present = std::any_of(target.level.kits.begin(), target.level.kits.end(),
                                   [&](const model::KitInstance& k) { return k.key == required; });
        const auto r = std::ranges::find_if(data.required, [&](const KitData::Required& k) { return k.kit.key == required; });
        if (!present && r != data.required.end() && r->source != nullptr) {
            present = content_present(target, r->kit, *r->source);
        }
        if (!present) {
            return refuse_kit<KitPlan>("KIT.REQUIRES", "The " + kit_called(kit) + " kit needs what the " + kit_called(required)
                                                           + " kit holds, and this level lacks it. Add the " + kit_called(required)
                                                           + " kit first.", required);
        }
    }
    plan.instance.key = kit.key;
    plan.instance.at = at;
    plan.instance.counter = 1 + static_cast<u32>(std::count_if(target.level.kits.begin(), target.level.kits.end(),
                                                               [&](const model::KitInstance& k) { return k.key == kit.key; }));

    std::unordered_map<u64, const model::Actor*> source_by_nodeid;
    std::unordered_map<u32, const model::Actor*> source_by_id;
    source_by_nodeid.reserve(source.actors.size());
    for (const model::Actor& a : source.actors) {
        source_by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);
        source_by_id.emplace(static_cast<u32>(a.id), &a);
    }
    const TargetHolds holds(target);
    const std::unordered_set<u64>& target_nodeids = holds.nodeids;
    std::unordered_set<std::string_view> target_types;
    std::unordered_set<u64> target_assets;
    for (const model::Actor& a : target.actors) {
        for (const model::ComponentInstance& c : a.components) target_types.insert(type_name_of(c.system));
    }
    std::map<std::pair<u32, u64>, u64> target_script_asset;   // (actor id, instance) -> asset
    for (const ScriptRow& row : script_rows(target)) {
        if (row.on) target_assets.insert(row.asset);
        target_script_asset[{static_cast<u32>(row.actor), static_cast<u64>(row.instance)}] = row.asset;
    }
    std::map<std::pair<u32, u64>, u64> source_script_asset;   // (actor id, instance) -> asset
    std::unordered_map<u64, u32>        source_runs;           // asset -> rows in the kit's source level
    for (const ScriptRow& row : script_rows(source)) {
        source_script_asset[{static_cast<u32>(row.actor), static_cast<u64>(row.instance)}] = row.asset;
        ++source_runs[row.asset];
    }
    const std::optional<persistence::KitKey> kit_key = persistence::parse_kit_key(kit.key);
    const bool is_kiosk = kit_key && kit_key->stock == persistence::KitKey::Stock::Kiosk;
    std::unordered_map<u64, std::unordered_set<u64>> host_assets;   // K-4: a listed host carries only these
    for (const kits::Script& s : kit.scripts) host_assets[s.host].insert(s.asset);
    // singletons.tsv names tables without the CRWin10 suffix that cr_type_name carries.
    std::unordered_set<std::string> singleton_types;
    for (const std::string& table : data.singletons) singleton_types.insert(table + "CRWin10");
    const std::unordered_set<std::string_view> singletons(singleton_types.begin(), singleton_types.end());
    std::unordered_set<u64> balance_owners;
    for (const kits::BalanceOwner& b : kit.balance_owners) balance_owners.insert(b.nodeid);

    std::vector<kits::Member> members = kit.members;
    for (const kits::BalanceOwner& b : kit.balance_owners) {
        const bool listed = std::any_of(members.begin(), members.end(), [&](const kits::Member& m) { return m.nodeid == b.nodeid; });
        if (!listed) members.push_back({b.nodeid, b.naming, kits::Pose::Fixed, kits::Why{kits::WhyKind::BalanceOwner}, std::nullopt});
    }
    // The level's names also say which instances exist: the kit list can be out of step with a hand-edited
    // level, and a counter an earlier instance used would mint names the level holds.
    for (bool used = true; used;) {
        used = false;
        for (const kits::Member& m : members) {
            const auto a = source_by_nodeid.find(m.nodeid);
            if (m.naming != kits::Naming::Mint || a == source_by_nodeid.end()) continue;
            Result<std::string> name = minted_name(kit.key, *a->second, plan.instance.counter, map_name);
            if (!name.has_value()) return forward<KitPlan>(name);
            if (target_nodeids.contains(static_cast<u64>(rad_hash(name.value())))) {
                used = true;
                ++plan.instance.counter;
                break;
            }
        }
    }
    Result<MintedCopies> minted_copies_held = minted_copies(target, kit.key, members, source_by_nodeid, plan.instance.counter - 1, map_name);
    if (!minted_copies_held.has_value()) return forward<KitPlan>(minted_copies_held);
    const MintedCopies& copies = minted_copies_held.value();

    // A repeat: the level records an earlier instance of this kit and still holds one of its kept pieces (the cart a
    // payload track belongs to). Every minted part belongs to that piece, so none enters twice. A kit with nothing
    // kept (a stock screen) is self-contained, and each add mints a new copy.
    const bool recorded = std::ranges::any_of(target.level.kits, [&](const model::KitInstance& k) { return k.key == kit.key; });
    const bool repeat = recorded && std::ranges::any_of(members, [&](const kits::Member& m) {
        const auto a = source_by_nodeid.find(m.nodeid);
        return m.naming == kits::Naming::Keep && a != source_by_nodeid.end() && held_piece(holds, m, *a->second).has_value();
    });
    // On a repeat a Mint member is held by the copy the earlier instance minted, so the level's pieces link to it.
    const auto held_here = [&](const kits::Member& m, const model::Actor& a) -> std::optional<HeldPiece> {
        if (std::optional<HeldPiece> held = held_piece(holds, m, a)) return held;
        const auto copy = copies.latest.find(m.nodeid);
        if (!repeat || copy == copies.latest.end()) return std::nullopt;
        return HeldPiece{copy->second, false};
    };

    // Missing only, by role (FS_K7 N1): a member filling a counted role enters only while the level has fewer of
    // that role than the checklist asks; what only left-out members pulled into the kit is left out with them.
    // Balance owners keep their own rule: a level's settings rows are not interchangeable with the kit's.
    std::unordered_map<u64, std::string> left_out;   // member -> the role the level already fills
    std::unordered_map<u64, u64> left_out_link;      // member -> the level's one holder of its role
    std::unordered_set<u64> refills;                 // role members the level lacks: KR12 lets them in on a repeat
    const SourceLevel source_refs = source_level(source, kit.source);
    // Delete unsets every field that named a deleted piece. A level's own stock actor whose field is unset where the
    // source names a piece lost such a link: that member comes back whatever its role's count (a track point is one
    // link of its chain, not one of an interchangeable many), and the field names it again.
    struct UnsetLink {
        const model::Actor*             actor{};
        const model::ComponentInstance* row{};
        FieldId                         field{};
        model::FieldValue               value;
        u64                             stock{};
    };
    std::vector<UnsetLink> unset_links;
    std::unordered_set<u64> named_by_unset_links;
    if (fill == KitFill::MissingOnly) {
        // A copy an earlier instance of this kit minted (a template's re-keyed track points) answers to its member's
        // minted name, not the stock one: its links are evidenced by the member it was minted from.
        std::unordered_map<u64, const model::Actor*> minted_from;
        for (const auto& [copy, member] : copies.member_of) minted_from.emplace(copy, source_by_nodeid.at(member));
        for (const model::Actor& a : target.actors) {
            if (data.staged_actor_ids.contains(static_cast<u32>(a.id))) continue;
            const model::Actor* from = nullptr;
            if (const auto stock = source_by_nodeid.find(static_cast<u64>(a.nodeid)); stock != source_by_nodeid.end()) {
                from = stock->second;
            } else if (const auto copy = minted_from.find(static_cast<u64>(a.nodeid)); copy != minted_from.end()) {
                from = copy->second;
            }
            if (from == nullptr) continue;
            for (const model::ComponentInstance& c : a.components) {
                const auto stock = std::ranges::find_if(from->components, [&](const model::ComponentInstance& s) {
                    return s.system == c.system && s.instance_name == c.instance_name;
                });
                if (stock == from->components.end()) continue;
                for (const auto& [field, value] : c.fields) {
                    if (held_u64(value) != codecs::kUnsetSymbol) continue;
                    const auto named = std::ranges::find(stock->fields, field, &std::pair<FieldId, model::FieldValue>::first);
                    if (named == stock->fields.end()) continue;
                    const std::optional<u64> was = held_u64(named->second);
                    if (!was || *was == codecs::kUnsetSymbol) continue;
                    unset_links.push_back({&a, &c, field, value, *was});
                    named_by_unset_links.insert(*was);
                }
            }
        }
    }
    if (fill == KitFill::MissingOnly && !data.source_roles.empty() && data.level_roles.size() == data.source_roles.size()) {
        std::vector<long long> short_by;
        for (const RoleCount& r : data.level_roles) short_by.push_back(static_cast<long long>(r.min) - static_cast<long long>(r.holders.size()));
        std::unordered_map<u64, std::vector<const kits::Member*>> kit_children;   // source parent nodeid -> members
        for (const kits::Member& m : members) {
            const auto a = source_by_nodeid.find(m.nodeid);
            if (a == source_by_nodeid.end() || !a->second->parent) continue;
            if (const auto up = source_by_id.find(static_cast<u32>(*a->second->parent)); up != source_by_id.end()) {
                kit_children[static_cast<u64>(up->second->nodeid)].push_back(&m);
            }
        }
        // Spawn points come as a set per kind and team (a team's spawns, the spectators'): the kit's set enters
        // whole where the level has no spawn of that kind and team, and not at all where it has one.
        using SpawnSet = std::pair<SpawnKind, Team>;
        std::set<SpawnSet> level_spawn_sets;
        for (const model::gameplay::Spawn& s : model::gameplay::read_gameplay(target).spawns) level_spawn_sets.insert({s.kind, s.team});
        std::unordered_map<u32, SpawnSet> source_spawn_set;
        for (const model::gameplay::Spawn& s : model::gameplay::read_gameplay(source).spawns) {
            source_spawn_set.emplace(static_cast<u32>(s.actor), SpawnSet{s.kind, s.team});
        }
        std::vector<const kits::Member*> dependents;
        std::vector<const kits::Member*> role_members;
        std::unordered_set<u64> left_by_role;
        for (const kits::Member& m : members) {
            const auto a = source_by_nodeid.find(m.nodeid);
            if (a == source_by_nodeid.end() || balance_owners.contains(m.nodeid) || m.why.kind == kits::WhyKind::BalanceOwner) continue;
            if (held_here(m, *a->second)) continue;
            if (const auto set = source_spawn_set.find(static_cast<u32>(a->second->id)); set != source_spawn_set.end()) {
                if (level_spawn_sets.contains(set->second)) left_out.emplace(m.nodeid, spawn_set_name(set->second.first, set->second.second));
                continue;
            }
            std::vector<std::size_t> roles;
            for (std::size_t i = 0; i < data.source_roles.size(); ++i) {
                if (data.source_roles[i].holders.contains(m.nodeid) || (kits::root_role(m.why) && kits::role_token(m.why.role) == data.source_roles[i].role)) roles.push_back(i);
            }
            if (roles.empty()) {
                dependents.push_back(&m);
                continue;
            }
            role_members.push_back(&m);
            if (named_by_unset_links.contains(m.nodeid)) {
                for (const std::size_t i : roles) --short_by[i];
                continue;
            }
            if (std::ranges::any_of(roles, [&](std::size_t i) { return short_by[i] > 0; })) {
                for (const std::size_t i : roles) --short_by[i];
                continue;
            }
            left_out.emplace(m.nodeid, data.level_roles[roles.front()].role);
            left_by_role.insert(m.nodeid);
            if (const std::unordered_set<u64>& h = data.level_roles[roles.front()].holders; h.size() == 1) left_out_link.emplace(m.nodeid, *h.begin());
        }
        // Role members can name each other (a payload path's track points each name the next): one that enters
        // takes along every left-out member it names, or that reference would dangle.
        for (bool grew = true; grew;) {
            grew = false;
            for (const kits::Member* m : role_members) {
                if (left_out.contains(m->nodeid)) continue;
                for (const model::ComponentInstance& c : source_by_nodeid.at(m->nodeid)->components) {
                    for (const auto& [field, value] : c.fields) {
                        const std::optional<u64> v = held_u64(value);
                        if (!v || !left_by_role.contains(*v) || !left_out.contains(*v)) continue;
                        if (classify_source_value(source_refs, c, field, value) != SourceRef::Actor) continue;
                        left_out.erase(*v);
                        left_out_link.erase(*v);
                        grew = true;
                    }
                }
            }
        }
        for (const kits::Member* m : role_members) {
            if (!left_out.contains(m->nodeid)) refills.insert(m->nodeid);
        }
        for (bool grew = true; grew;) {
            grew = false;
            for (const kits::Member* d : dependents) {
                if (left_out.contains(d->nodeid)) continue;
                const kits::Why& why = d->why;
                std::vector<u64> pulled_by;
                if (why.kind == kits::WhyKind::Ref) {
                    pulled_by.push_back(why.from);
                } else if (why.kind == kits::WhyKind::ChildOf) {
                    const model::Actor& a = *source_by_nodeid.at(d->nodeid);
                    if (const auto up = a.parent ? source_by_id.find(static_cast<u32>(*a.parent)) : source_by_id.end(); up != source_by_id.end()) {
                        pulled_by.push_back(static_cast<u64>(up->second->nodeid));
                    }
                } else if (why.kind == kits::WhyKind::ParentOf) {
                    if (const auto kids = kit_children.find(d->nodeid); kids != kit_children.end()) {
                        for (const kits::Member* k : kids->second) pulled_by.push_back(k->nodeid);
                    }
                }
                if (pulled_by.empty() || !std::ranges::all_of(pulled_by, [&](u64 p) { return left_out.contains(p); })) continue;
                left_out.emplace(d->nodeid, left_out.at(pulled_by.front()));
                grew = true;
            }
        }
    }

    // Spawns by id (§10.5).
    std::unordered_map<u32, model::gameplay::Spawn> source_spawn;
    for (const model::gameplay::Spawn& s : model::gameplay::read_gameplay(source).spawns) source_spawn.emplace(static_cast<u32>(s.actor), s);
    std::vector<KitSpawn> spawns;
    for (const kits::Member& m : members) {
        const auto a = source_by_nodeid.find(m.nodeid);
        if (a == source_by_nodeid.end() || left_out.contains(m.nodeid)) continue;
        if (const auto s = source_spawn.find(static_cast<u32>(a->second->id)); s != source_spawn.end()) {
            spawns.push_back({m.nodeid, static_cast<u32>(s->second.team), s->second.id});
        }
    }
    Result<std::vector<SpawnDecision>> decided = place_kit_spawns(target, spawns, {});
    if (!decided.has_value()) return forward<KitPlan>(decided);
    std::unordered_map<u64, SpawnDecision> spawn_decision;
    for (SpawnDecision& d : decided.value()) spawn_decision.emplace(d.source_nodeid, std::move(d));

    Result<std::unordered_map<u64, u64>> level_aliases = held_aliases(target);
    if (!level_aliases.has_value()) return forward<KitPlan>(level_aliases);
    // Stock runs a map's round on its mode host: Fission's and Gauss's 2370c16db6a58f05 carries the mode logic
    // d15781bb beside the payload round 45e8df51. A kit script host whose name the level gives its own host hands
    // its scripts to that host, when the kit's source ran them beside every script the level's host runs and the
    // level's host has every other component the kit's has. Anything else would split what stock keeps together.
    std::unordered_map<u64, u64> graft_onto;   // kit host -> the level's host that takes its scripts
    std::unordered_map<u64, u64> runs_kit_scripts;   // kit host -> the level's host under its name already running them
    // The stock lobby's disc runs the match disc's scripts with other settings: goals don't count and it returns to a
    // place 500 m below. When the match's rules enter, it takes the kit's settings and the scripts it lacks.
    std::optional<u64> joins_match;
    {
        std::unordered_map<u32, std::unordered_set<u64>> source_host_runs, target_host_runs;
        for (const ScriptRow& row : script_rows(source)) source_host_runs[static_cast<u32>(row.actor)].insert(row.asset);
        std::unordered_map<u32, std::vector<std::pair<u64, u64>>> target_host_slots;   // host -> (asset, instance)
        for (const ScriptRow& row : script_rows(target)) {
            target_host_runs[static_cast<u32>(row.actor)].insert(row.asset);
            target_host_slots[static_cast<u32>(row.actor)].emplace_back(row.asset, static_cast<u64>(row.instance));
        }
        std::unordered_set<u64> taken;
        const auto with_role = [&](kits::Role role) -> std::optional<u64> {
            const auto m = std::ranges::find_if(kit.members, [&](const kits::Member& k) { return kits::root_role(k.why) == role; });
            return m == kit.members.end() ? std::nullopt : std::optional<u64>(m->nodeid);
        };
        const std::optional<u64> kit_disc = with_role(kits::Role::Disc), kit_rules = with_role(kits::Role::RulesActor);
        const bool rules_enter = !clash && kit_rules && std::ranges::none_of(kit.scripts, [&](const kits::Script& s) { return s.host == *kit_rules && target_assets.contains(s.asset); });
        for (const kits::Member& m : members) {
            if (!rules_enter || m.nodeid != kit_disc || !source_by_nodeid.contains(m.nodeid)) continue;
            const std::optional<HeldPiece> held = held_here(m, *source_by_nodeid.at(m.nodeid));
            const model::Actor* own = held && held->nodeid != m.nodeid ? model::find_actor_by_nodeid(target, static_cast<ActorNameHash>(held->nodeid)) : nullptr;
            if (own == nullptr) continue;
            joins_match = held->nodeid;
            graft_onto.emplace(m.nodeid, held->nodeid);
            taken.insert(held->nodeid);
        }
        for (const auto& [alias, to] : kit.aliases) {
            if (graft_onto.contains(to)) continue;
            const auto held = level_aliases.value().find(alias);
            const auto kit_host = source_by_nodeid.find(to);
            // The holder may be the kit host itself, under its own nodeid: combat_match places Dyson's mode host, and
            // capture point's round grafts onto it.
            if (!host_assets.contains(to) || held == level_aliases.value().end() || kit_host == source_by_nodeid.end()) {
                continue;
            }
            const model::Actor* level_host = model::find_actor_by_nodeid(target, static_cast<ActorNameHash>(held->second));
            if (level_host == nullptr) continue;
            // The level's holder takes the scripts only when it plays the role the kit host played in its source: it
            // runs a script the source host ran, but none the kit brings for it (then it is the kit host's own
            // counterpart). Any other holder keeps the name as a held name is kept (KIT.ALREADY_HAS, KIT.ALIAS_HELD).
            const std::unordered_set<u64>& level_runs = target_host_runs[static_cast<u32>(level_host->id)];
            const std::unordered_set<u64>& together = source_host_runs[static_cast<u32>(kit_host->second->id)];
            const bool same_role = std::ranges::any_of(level_runs, [&](u64 asset) { return together.contains(asset); });
            const bool counterpart = std::ranges::any_of(kit.scripts, [&](const kits::Script& s) { return s.host == to && level_runs.contains(s.asset); });
            if (counterpart && !perf::mutant("repeat_host_unheld")) runs_kit_scripts.emplace(to, held->second);
            if (!same_role || counterpart) continue;
            // A host that yields a singleton to the level's hands it the name too (the alias pass below).
            const bool yields_singleton = std::ranges::any_of(kit_host->second->components, [&](const model::ComponentInstance& c) {
                return singletons.contains(type_name_of(c.system)) && target_types.contains(type_name_of(c.system));
            });
            if (yields_singleton) continue;
            const auto refuse_host = [&] {
                return refuse_about<KitPlan>("KIT.HOST_CLASH", other_match_message(kit, target), held->second, foundation::IdKind::Actor);
            };
            // A level host's script under an instance name the kit host also fills in its source, with a script the kit
            // leaves behind, is that slot's level-own counterpart (each stock combat host runs its level's own
            // level_script), so it does not split what stock keeps together. Nor does a script the map authored
            // (a blank's stand-in round): stock never ran it anywhere, and a kit script for its slot takes the slot.
            const auto level_own_slot = [&](u64 instance) {
                const auto source = source_script_asset.find({static_cast<u32>(kit_host->second->id), instance});
                return source != source_script_asset.end()
                       && std::ranges::none_of(kit.scripts, [&](const kits::Script& s) { return s.host == to && s.asset == source->second; });
            };
            for (const auto& [asset, instance] : target_host_slots[static_cast<u32>(level_host->id)]) {
                if (!together.contains(asset) && !level_own_slot(instance) && !data.authored_scripts.contains(asset)) return refuse_host();
            }
            std::unordered_set<u64> level_systems;
            for (const model::ComponentInstance& c : level_host->components) level_systems.insert(static_cast<u64>(c.system));
            for (const model::ComponentInstance& c : kit_host->second->components) {
                if (source_script_asset.contains({static_cast<u32>(kit_host->second->id), static_cast<u64>(c.instance_name)})) continue;
                if (!level_systems.contains(static_cast<u64>(c.system))) return refuse_host();
            }
            if (!taken.insert(held->second).second) return refuse_host();
            graft_onto.emplace(to, held->second);
        }
    }

    // Who enters, and under which nodeid. `placed_as` maps every source nodeid a reference may name to the
    // nodeid it names in the target: an entering member's own, or the target's piece a skipped one links to.
    std::vector<const kits::Member*> entering;
    std::vector<const kits::Member*> grafting;   // kit hosts whose scripts go onto the level's host (graft_onto)
    std::unordered_map<u64, u64> placed_as;
    std::optional<u64>       first_present;   // set: All refuses, with one sentence that names everything in `present`
    std::vector<std::string> present;
    const auto refuse_present = [&](std::string called, u64 piece) {
        if (!first_present) first_present = piece;
        if (!called.empty() && std::ranges::find(present, called) == present.end()) present.push_back(std::move(called));
    };
    std::unordered_set<u64> names;
    std::unordered_map<u64, std::string> minted;
    std::unordered_set<u64> mode_skipped;        // the kit's own rules, left out under the level's (clash)
    std::unordered_set<u64> refs_from_skipped;   // skipped members whose refs pulled others in
    std::vector<std::string> skipped_rules, mode_bound_members;
    std::vector<std::string> held_roles;   // distinct, in member order, for KIT.NOTHING_TO_ADD
    struct Restore {
        u64                     piece;
        const model::Actor*     from;
        std::vector<CsNameHash> systems;
    };
    std::vector<Restore> restores;
    std::vector<std::pair<const model::Actor*, const model::Actor*>> zoneless;   // the level's piece, the kit's object
    for (const kits::Member& m : members) {
        const auto found = source_by_nodeid.find(m.nodeid);
        if (found == source_by_nodeid.end()) {
            return refuse_about<KitPlan>("KIT.SOURCE.MISSING", "The " + kit_called(kit) + " kit names object " + actor_called(m.nodeid)
                                                                 + ", which its source level does not hold.", m.nodeid, foundation::IdKind::Actor);
        }
        const model::Actor& a = *found->second;
        const std::optional<std::string> identity = m.identity ? m.identity : model::gameplay_identity(a);
        const auto skip = [&](std::string code, std::string sentence, std::optional<u64> link) {
            if (link) placed_as[m.nodeid] = *link;
            plan.skipped.push_back({m.nodeid, std::move(code), std::move(sentence)});
        };
        if (balance_owners.contains(m.nodeid) && target_nodeids.contains(m.nodeid)) {
            skip("KIT.BALANCE_PRESENT", "The level already holds balance owner " + actor_called(m.nodeid) + ".", m.nodeid);
            continue;
        }
        if (clash && mode_rules_member(m.why)) {
            skip("KIT.MODE_SINGLETON", "This level keeps its own " + level_mode + " rules; the " + kit_mode + " kit's "
                                           + shown_local(a) + " (" + rules_why_text(m.why) + ") is not added.", std::nullopt);
            mode_skipped.insert(m.nodeid);
            refs_from_skipped.insert(m.nodeid);
            skipped_rules.push_back(shown_local(a) + " (" + rules_why_text(m.why) + ")");
            continue;
        }
        // A Mint member's own source object is the level's piece under Missing only; All mints another copy.
        const std::optional<HeldPiece> held = held_here(m, a);
        const model::Actor* const piece_here = held && !kit.root_shapes.empty() ? model::find_actor_by_nodeid(target, static_cast<ActorNameHash>(held->nodeid)) : nullptr;
        const bool completes = piece_here != nullptr && m.naming == kits::Naming::Keep && lacks_its_zone(target, kit, *piece_here, data.co_loaded_shape_keys);
        if (completes) zoneless.emplace_back(piece_here, &a);
        if (const auto onto = graft_onto.find(m.nodeid); onto != graft_onto.end()) {
            skip("KIT.HOST_SHARED", "The kit's scripts on " + shown_local(a) + " run on the level's " + actor_called(onto->second)
                                        + ", which answers to the same name, as in stock.", onto->second);
            grafting.push_back(&m);
            continue;
        }
        if (held && (held->by_identity || m.naming == kits::Naming::Keep || fill == KitFill::MissingOnly)) {
            const u64 piece = held->nodeid;
            const std::string what = identity ? *identity : shown_local(a);
            // A singleton the level no longer has (its spectator camera deleted after this member entered without
            // one) comes back from the kit's copy onto the level's piece.
            std::vector<CsNameHash> missing_singletons;
            for (const model::ComponentInstance& c : a.components) {
                const std::string_view type = type_name_of(c.system);
                if (singletons.contains(type) && !target_types.contains(type)) missing_singletons.push_back(c.system);
            }
            if (!missing_singletons.empty()) restores.push_back({piece, &a, std::move(missing_singletons)});
            if (fill == KitFill::All && !completes) {
                refuse_present(identity ? *identity : std::string(pieces_called(m.why)), piece);
            }
            skip("KIT.ALREADY_HAS", "The level's own " + what + " is used.", piece);
            continue;
        }
        // The earlier instance grafted this host's scripts onto the level's host, so that host is the piece; otherwise
        // it would enter as a second host whose scripts all drop as already running.
        if (const auto host = runs_kit_scripts.find(m.nodeid); repeat && host != runs_kit_scripts.end()) {
            skip("KIT.ALREADY_HAS", "The level's " + actor_called(host->second) + " already runs the scripts the kit's " + shown_local(a)
                                        + " carries.",
                 host->second);
            continue;
        }
        // KR12: a repeat adds none of the parts its earlier instance minted or left out, whatever names they now carry,
        // except a minted part whose counted role the level is now short of (a deleted loadout terminal). Missing only
        // (Restore) found every copy the level holds above, under any name it was minted with, so a part not found here
        // was lost: it comes back as that instance's copy, as a kept piece the level no longer holds enters again.
        if (repeat && m.naming != kits::Naming::Keep && !refills.contains(m.nodeid)
            && (fill == KitFill::All || perf::mutant("restore_skips_minted"))) {
            skip("KIT.ALREADY_HAS", "This level holds an earlier " + kit_called(kit) + " kit, and " + shown_local(a) + " belongs to it.",
                 held ? std::optional<u64>(held->nodeid) : std::nullopt);
            continue;
        }
        if (const auto role = left_out.find(m.nodeid); role != left_out.end()) {
            const auto link = left_out_link.find(m.nodeid);
            if (std::ranges::find(held_roles, role->second) == held_roles.end()) held_roles.push_back(role->second);
            skip("KIT.ROLE_HELD", "The level has its own " + role->second + ", so the kit's " + shown_local(a) + " is not added.",
                 link == left_out_link.end() ? std::nullopt : std::optional<u64>(link->second));
            continue;
        }
        if (const auto d = spawn_decision.find(m.nodeid); d != spawn_decision.end() && d->second.action == SpawnDecision::Action::Skip) {
            skip("KIT.SPAWN_SKIPPED", "Spawn point " + std::to_string(source_spawn.at(static_cast<u32>(a.id)).id) + " was not added: "
                                          + d->second.reason + ".", std::nullopt);
            continue;
        }
        u64 nodeid = m.nodeid;
        if (m.naming == kits::Naming::Mint) {
            const u32 counter = repeat ? plan.instance.counter - 1 : plan.instance.counter;
            Result<std::string> name = minted_name(kit.key, a, counter, map_name);
            if (!name.has_value()) return forward<KitPlan>(name);
            minted.emplace(m.nodeid, name.value());
            nodeid = static_cast<u64>(rad_hash(name.value()));
        }
        if (target_nodeids.contains(nodeid) || !names.insert(nodeid).second) {
            return refuse_about<KitPlan>("KIT.NAME_TAKEN", "Object " + shown_local(a) + " of the " + kit_called(kit) + " kit would take a "
                                                         "name the level already uses.", nodeid, foundation::IdKind::Actor);
        }
        placed_as[m.nodeid] = nodeid;
        entering.push_back(&m);
    }
    // Members enter in the source's actor-table order, so a kit re-added where it was stripped takes its old
    // rows back in stock order (the freed slots fill first, author_insert_kit_actors).
    {
        Result<std::vector<const model::Actor*>> source_rows = codecs::actor_table_order(source);
        if (!source_rows.has_value()) return forward<KitPlan>(source_rows);
        std::unordered_map<u64, std::size_t> source_row;
        for (std::size_t i = 0; i < source_rows.value().size(); ++i) source_row.emplace(static_cast<u64>(source_rows.value()[i]->nodeid), i);
        std::stable_sort(entering.begin(), entering.end(), [&](const kits::Member* x, const kits::Member* y) {
            return source_row.at(x->nodeid) < source_row.at(y->nodeid);
        });
    }

    std::unordered_set<u64> gives_up_singleton;   // entering members whose singleton component yields to the level's
    for (const kits::Member* m : entering) {
        for (const model::ComponentInstance& c : source_by_nodeid.at(m->nodeid)->components) {
            const std::string_view type = type_name_of(c.system);
            if (singletons.contains(type) && target_types.contains(type)) gives_up_singleton.insert(m->nodeid);
        }
    }
    std::vector<std::pair<u64, u64>> aliases;
    std::unordered_set<u64> alias_names;   // names that resolve in the level after insertion; refs to them stay as written
    for (const auto& [alias, to] : kit.aliases) {
        const auto p = placed_as.find(to);
        if (p == placed_as.end()) continue;
        alias_names.insert(alias);
        const auto held = level_aliases.value().find(alias);
        if (held == level_aliases.value().end()) {
            aliases.emplace_back(alias, p->second);
            continue;
        }
        if (held->second == p->second) continue;
        // The level already resolves this name to its own object, and an alias names one actor. If the kit's
        // holder yields a singleton to the level's (§10.5: the arena rules actor loses its spectator camera;
        // stock names every camera host 0xBDFD09D890BC2055), the name follows the singleton and stays the
        // level's under either fill, so kit refs by that name reach the camera the level keeps. Otherwise
        // the name is an identity like any other: All refuses, Missing only keeps the level's.
        const auto holder = source_by_nodeid.find(to);
        const std::string what = holder != source_by_nodeid.end() ? shown_local(*holder->second) : actor_called(to);
        if (!gives_up_singleton.contains(to)) {
            const std::string name = foundation::id_name(alias, foundation::IdKind::Actor);
            const std::string holding = name.starts_with("unnamed ") ? "an object with the same name as " + what : "an object called " + name;
            if (fill == KitFill::All) {
                refuse_present(holding, held->second);
                continue;
            }
            Diagnostic note{Severity::Warning, "KIT.ALIAS_HELD", "This map already has " + holding
                            + " and keeps it; scripts that look for that name do not reach the one just added.", what, {}};
            note.subject_id = to;
            note.subject_kind = foundation::IdKind::Actor;
            plan.notes.push_back(std::move(note));
        }
        plan.skipped.push_back({to, "KIT.ALIAS_HELD", "The level's own object " + actor_called(held->second) + " answers to the name "
                                + actor_called(alias) + "."});
    }
    if (first_present) return refuse_about<KitPlan>("KIT.ALREADY_HAS", already_has_message(present), *first_present, foundation::IdKind::Actor);

    const KitPlacement place = kit_placement(kit.anchor, at);
    std::vector<KitActor> actors;
    std::vector<model::Resource> table_states;
    std::unordered_set<u64> state_names;
    std::vector<PlacedMember> placed;
    // Rev 2.3.1: the gun pool stays at the source's stash coordinates, spatial tables and all.
    std::unordered_set<u64> gun_pool_roots;
    for (const kits::Member& m : kit.members) {
        if (kits::root_role(m.why) == kits::Role::GunPool) gun_pool_roots.insert(m.nodeid);
    }
    const auto in_gun_pool = [&](const model::Actor& a) {
        for (const model::Actor* x = &a; x != nullptr;) {
            if (gun_pool_roots.contains(static_cast<u64>(x->nodeid))) return true;
            if (!x->parent) return false;
            const auto up = source_by_id.find(static_cast<u32>(*x->parent));
            x = up == source_by_id.end() ? nullptr : up->second;
        }
        return false;
    };
    actors.reserve(entering.size());
    std::optional<ShapeKeyPool> shape_keys;   // read once, only for a scene-block member
    std::optional<std::unordered_map<u64, model::SceneNode>> target_free_nodes;   // decoded once, only when needed
    std::vector<std::pair<u64, ActorTemplate>> grafts;   // the level's host, and the kit host's script rows it gains
    std::vector<std::pair<u64, model::ComponentInstance>> slot_takes;   // the level's host, and a kit row for a slot its own graph holds
    std::vector<const kits::Member*> building = entering;
    building.insert(building.end(), grafting.begin(), grafting.end());
    std::vector<u64> shape_owners;
    for (const kits::Member* m : entering)
        if (source_by_nodeid.at(m->nodeid)->scene_node) shape_owners.push_back(m->nodeid);
    for (const auto& [piece, from] : zoneless)
        if (from->scene_node) shape_owners.push_back(static_cast<u64>(from->nodeid));
    Result<std::unordered_map<u64, codecs::LiftedShapes>> source_shapes = codecs::lift_shapes_of_actors(source, shape_owners);
    if (!source_shapes.has_value()) return forward<KitPlan>(source_shapes);
    for (const kits::Member* m : building) {
        const model::Actor& a = *source_by_nodeid.at(m->nodeid);
        const u64 nodeid = placed_as.at(m->nodeid);
        const bool graft = graft_onto.contains(m->nodeid);
        KitActor out;
        out.nodeid = static_cast<ActorNameHash>(nodeid);
        out.name = m->naming == kits::Naming::Keep ? a.name : minted.at(m->nodeid);
        // K3b: a scene-block member enters the target's block with its own type-0 node and its shapes (§4.2a).
        // Its stock word48 indexes the source's PVS, so the target gives it a new one (G4).
        if (graft) {
            // The level's host keeps its own scene node.
        } else if (a.scene_node) {
            if (!shape_keys) {
                Result<ShapeKeyPool> pool = shape_key_pool(target, data.co_loaded_shape_keys);
                if (!pool.has_value()) return forward<KitPlan>(pool);
                shape_keys = std::move(pool.value());
            }
            Result<model::SceneNode> node = kit_member_scene_node(*a.scene_node, source_shapes.value().at(m->nodeid), nodeid, *shape_keys);
            if (!node.has_value()) return forward<KitPlan>(node);
            out.scene_node = std::move(node.value());
        } else {
            // A nodeless member placed under the nodeid of a scene-block actor the target deleted would read as an
            // unmigrated scene at export (SCN.GRAPH.NO_SOURCE), so it takes that stored node fresh, as G7 does.
            if (!target_free_nodes) {
                Result<std::unordered_map<u64, model::SceneNode>> free = codecs::free_stored_scene_nodes(target);
                if (!free.has_value()) return forward<KitPlan>(free);
                target_free_nodes = std::move(free.value());
            }
            if (const auto node = target_free_nodes->find(nodeid); node != target_free_nodes->end()) out.scene_node = node->second;
        }
        const model::Actor* source_parent = nullptr;
        if (a.parent) {
            if (const auto p = source_by_id.find(static_cast<u32>(*a.parent)); p != source_by_id.end()) source_parent = p->second;
        }
        if (source_parent != nullptr) {
            const u64 up = static_cast<u64>(source_parent->nodeid);
            if (const auto p = placed_as.find(up); p != placed_as.end()) out.parent = static_cast<ActorNameHash>(p->second);
            else if (target_nodeids.contains(up)) out.parent = source_parent->nodeid;
        }

        bool spatial = m->pose == kits::Pose::Placed;
        const bool level_anchored = !gun_pool_roots.empty() && in_gun_pool(a);
        bool dropped_camera = false;
        for (const model::ComponentInstance& c : a.components) {
            const std::string_view type = type_name_of(c.system);
            if (spatial_table(type) && !level_anchored) spatial = true;
            if (singletons.contains(type) && target_types.contains(type)) {
                dropped_camera = dropped_camera || type == "CR15NetSpectatorCameraCRWin10";
                continue;
            }
            const auto asset = source_script_asset.find({static_cast<u32>(a.id), static_cast<u64>(c.instance_name)});
            if (graft && asset == source_script_asset.end()) continue;
            if (asset != source_script_asset.end()) {
                const auto listed = host_assets.find(m->nodeid);
                if (listed != host_assets.end() && !listed->second.contains(asset->second)) continue;
                // Only a script the source level runs once is a level-wide singleton. One its source runs on
                // several hosts (each launcher's d7e66546) runs per host, so a copy elsewhere does not stand in. A kiosk's
                // script drives its own pieces, so every kiosk runs one.
                if (!is_kiosk && !(graft && joins_match == nodeid) && target_assets.contains(asset->second) && source_runs.at(asset->second) == 1) {
                    plan.skipped.push_back({m->nodeid, "KIT.SCRIPT_PRESENT", "The level already runs script " + script_called(asset->second) + "."});
                    continue;
                }
            }
            out.components.push_back(c);
        }
        for (const model::ComponentInstance& c : a.components) {
            const std::string_view type = type_name_of(c.system);
            if (!graft && singletons.contains(type) && target_types.contains(type)) {
                plan.skipped.push_back({m->nodeid, "KIT.SINGLETON", "The level already has a " + std::string(type) + "; the kit's is not added."});
            }
        }
        // §10.5: the rules actor that loses its camera also loses the camera's input.
        if (dropped_camera) {
            std::erase_if(out.components, [](const model::ComponentInstance& c) { return type_name_of(c.system) == "CInputCRWin10"; });
        }

        if (spatial) {
            out.transform.rot = place_rotation(place, a.transform.rot);
            out.transform.pos = place_point(place, a.transform.pos);
            out.transform.scale = a.transform.scale;
            const bool host_at_identity = identity_pose(a.transform) && identity_pose(out.transform);
            const bool transform_parented = has_transform_parent(a);
            for (model::ComponentInstance& c : out.components) {
                // Actor data is not a CR record and holds no positions; the reference pass below rewrites its script references.
                if (c.system == codecs::actor_extras_system()) continue;
                // An export-carried component is moved by the export; the frames still say whether every value is known.
                // So is a zone that already says where its shapes were right (a zone of the maker's own in a saved piece).
                const bool carried = export_carries(type_name_of(c.system)) || codecs::stored_zone_reference(c).has_value();
                model::ComponentInstance probe;
                if (carried) probe = c;
                const Status s = apply_kit_frames(carried ? probe : c, data.frames, place, transform_parented, host_at_identity);
                std::vector<Diagnostic> d(s.diagnostics().begin(), s.diagnostics().end());
                for (Diagnostic& x : d) name_subject(x, a);
                if (!s.ok()) return Result<KitPlan>(std::move(d));
                if (!carried && codecs::is_zone_system(c.system)) codecs::store_zone_reference(c, out.transform);
                plan.notes.insert(plan.notes.end(), d.begin(), d.end());
            }
        } else {
            out.transform = a.transform;
        }

        if (const auto d = spawn_decision.find(m->nodeid); d != spawn_decision.end() && d->second.action == SpawnDecision::Action::Renumber) {
            if (Status s = model::gameplay::stamp_spawn(out.components, d->second.id); !s.ok()) {
                return Result<KitPlan>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
            }
        }

        // References: a member's own nodeid and every other placed source actor follow placed_as.
        const bool root_role = kits::root_role(m->why).has_value();
        const std::optional<u64> pulled_from = ref_from(m->why);
        bool mode_bound = clash && (mode_play_root(m->why, kit.mode)
                                    || (source_parent != nullptr && mode_skipped.contains(static_cast<u64>(source_parent->nodeid)))
                                    || (pulled_from && refs_from_skipped.contains(*pulled_from)));
        for (model::ComponentInstance& c : out.components) {
            const std::unordered_set<const model::FieldValue*> script_params = script_actor_params(c);
            const bool extras = c.system == codecs::actor_extras_system() && c.instance_name == codecs::actor_extras_instance_name();
            for (auto& [field, value] : c.fields) {
                const std::optional<u64> v = held_u64(value);
                if (!v) continue;
                if (*v == m->nodeid) {
                    if (std::holds_alternative<Symbol64>(value.v)) set_u64(value, nodeid);
                    continue;
                }
                // One object answers to a name: a renamed piece leaves it to the level's own, as a duplicate does.
                if (extras && field == codecs::actor_extra_field(codecs::ActorExtra::NameSymbol)) {
                    if (!is_kiosk && m->naming == kits::Naming::Mint && level_aliases.value().contains(*v)) set_u64(value, codecs::kUnsetSymbol);
                    continue;
                }
                // Prefab membership (the execution graph's prefabid, which scripts resolve names in) follows a
                // carried root; a root the kit leaves behind makes the member standalone, as a copy is. A prefabid
                // naming no source actor is a prefab identity that stock instances share, so it travels verbatim.
                if (extras && field == codecs::actor_extra_field(codecs::ActorExtra::PrefabId)) {
                    if (const auto to = placed_as.find(*v); to != placed_as.end()) set_u64(value, to->second);
                    else if (!target_nodeids.contains(*v)
                             && model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(*v)) != nullptr) {
                        set_u64(value, codecs::kUnsetSymbol);
                    }
                    continue;
                }
                if (classify_source_value(source_refs, c, field, value) != SourceRef::Actor) continue;
                if (const auto to = placed_as.find(*v); to != placed_as.end()) {
                    set_u64(value, to->second);
                } else if (alias_names.contains(*v) || target_nodeids.contains(*v)) {
                    continue;
                } else if (mode_skipped.contains(*v)) {
                    // The kit's rules stayed behind; the member is listed in KIT.MODE_CLASH instead of KIT.DANGLING.
                    mode_bound = true;
                    if (script_params.contains(&value)) {
                        plan.nulled_script_refs += null_script_ref(value);
                    }
                } else if (script_params.contains(&value)) {
                    // F4: what CScriptInstance::RefreshActors makes of an actor the level lacks, written outright.
                    plan.nulled_script_refs += null_script_ref(value);
                } else {
                    Diagnostic d{root_role ? Severity::Blocking : Severity::Warning, "KIT.DANGLING",
                                 shown_local(a) + " names object " + actor_called(*v) + ", which neither the kit nor this level holds.",
                                 {}, {}};
                    name_subject(d, a);
                    if (root_role) return Result<KitPlan>(std::vector<Diagnostic>{d});
                    plan.notes.push_back(std::move(d));
                }
            }
        }

        if (!graft && !kit.root_shapes.empty()) {
            if (!shape_keys) {
                Result<ShapeKeyPool> pool = shape_key_pool(target, data.co_loaded_shape_keys);
                if (!pool.has_value()) return forward<KitPlan>(pool);
                shape_keys = std::move(pool.value());
            }
            Status carried = carry_root_shapes(source, kit.root_shapes, nodeid, out.scene_node, out.components, *shape_keys);
            if (!carried.ok()) return Result<KitPlan>(std::vector<Diagnostic>(carried.diagnostics().begin(), carried.diagnostics().end()));
        }

        if (mode_bound) mode_bound_members.push_back(shown_local(a));

        Result<ActorTemplate> tmpl = template_from_actor(source, a.id);
        if (!tmpl.has_value()) return forward<KitPlan>(tmpl);
        if (graft) {
            const model::Actor& level_host = *model::find_actor_by_nodeid(target, static_cast<ActorNameHash>(nodeid));
            std::vector<model::ComponentInstance> gained;
            for (model::ComponentInstance& c : out.components) {
                const auto held = target_script_asset.find({static_cast<u32>(level_host.id), static_cast<u64>(c.instance_name)});
                const auto own = held == target_script_asset.end() ? data.authored_scripts.end() : data.authored_scripts.find(held->second);
                const auto asset = source_script_asset.find({static_cast<u32>(a.id), static_cast<u64>(c.instance_name)});
                const bool in_slot = held != target_script_asset.end() && model::find_component(level_host, c.system, c.instance_name) != nullptr;
                const bool takes_settings = in_slot && joins_match == nodeid && held->second == asset->second;
                if (in_slot && joins_match == nodeid && !takes_settings && own == data.authored_scripts.end()) continue;   // the level's own script stays
                if (!takes_settings && (own == data.authored_scripts.end() || !in_slot)) {
                    gained.push_back(std::move(c));
                    continue;
                }
                if (!takes_settings) {
                    plan.notes.push_back({Severity::Warning, "KIT.SCRIPT_REPLACED",
                                          "The map's own script " + own->second + " on " + shown_local(level_host) + " gives its slot to the "
                                              + kit_called(kit) + " kit's script " + script_called(asset->second)
                                              + "; the graph stays in the map's scripts.",
                                          kit.key, {}, 0, foundation::IdKind::Kit});
                }
                // The row number is the map's own: the donor level's would leave a gap in the script table.
                const auto is_slot = [](const auto& f) { return f.first == codecs::slot_field(); };
                const auto& kept = model::find_component(level_host, c.system, c.instance_name)->fields;
                const auto from = std::ranges::find_if(kept, is_slot);
                const auto to = std::ranges::find_if(c.fields, is_slot);
                if (from != kept.end() && to != c.fields.end()) to->second = from->second;
                if (takes_settings) {
                    const auto kept_as_is = [&](const auto& f) {
                        return std::ranges::any_of(kept, [&](const auto& k) { return k.first == f.first && same_value(k.second, f.second); });
                    };
                    if (kept.size() == c.fields.size() && std::ranges::all_of(c.fields, kept_as_is)) continue;
                    if (std::ranges::none_of(plan.notes, [](const Diagnostic& n) { return n.code == "KIT.DISC_SETTINGS"; })) {
                        plan.notes.push_back({Severity::Warning, "KIT.DISC_SETTINGS",
                                              "This map's own disc now has the settings of the arena's disc, so that goals count. Settings you "
                                              "changed in its scripts are replaced; Undo brings them back.",
                                              shown_local(level_host), {}, held->second, foundation::IdKind::Actor});
                        plan.notes.back().subject_id = nodeid;
                    }
                }
                slot_takes.emplace_back(nodeid, std::move(c));
            }
            if (!gained.empty()) {
                tmpl.value().components = std::move(gained);
                grafts.emplace_back(nodeid, std::move(tmpl.value()));
            }
            continue;
        }
        for (model::Resource& state : tmpl.value().table_states) {
            if (state_names.insert(static_cast<u64>(state.name)).second) table_states.push_back(std::move(state));
        }
        placed.push_back({m->nodeid, ActorId{}, static_cast<ActorNameHash>(nodeid)});
        actors.push_back(std::move(out));
    }

    // A singleton type enters once: with an entering member that carries it, else on the first piece restored.
    std::unordered_set<std::string_view> supplied;
    for (const kits::Member* m : entering) {
        for (const model::ComponentInstance& c : source_by_nodeid.at(m->nodeid)->components) {
            if (singletons.contains(type_name_of(c.system))) supplied.insert(type_name_of(c.system));
        }
    }
    std::vector<AuthoredCommand> parts;
    // The restores and the members may each create tables and declare them, all against `target`.
    CompoundTables tables_so_far;
    for (const Restore& r : restores) {
        const auto piece = std::ranges::find(target.actors, static_cast<ActorNameHash>(r.piece), &model::Actor::nodeid);
        if (piece == target.actors.end()) continue;
        std::vector<CsNameHash> systems;
        for (CsNameHash s : r.systems) {
            if (supplied.insert(type_name_of(s)).second) systems.push_back(s);
        }
        if (systems.empty()) continue;
        // §10.5: the camera's input left with the camera, so it returns with it.
        const bool camera = std::ranges::any_of(systems, [](CsNameHash s) { return type_name_of(s) == "CR15NetSpectatorCameraCRWin10"; });
        for (const model::ComponentInstance& c : r.from->components) {
            if (camera && type_name_of(c.system) == "CInputCRWin10") systems.push_back(c.system);
        }
        Result<ActorTemplate> donor = template_from_actor(source, r.from->id);
        if (!donor.has_value()) return forward<KitPlan>(donor);
        Result<AuthoredCommand> gained = author_add_rows(target, piece->id, donor.value(), systems, label, &tables_so_far);
        if (!gained.has_value()) return forward<KitPlan>(gained);
        parts.push_back(std::move(gained.value()));
        plan.notes.push_back({Severity::Info, "KIT.SINGLETON_RESTORED", "The level had lost its " + std::string(type_name_of(systems.front()))
                              + "; the kit's comes back on " + shown_local(*piece) + ".", shown_local(*piece), {},
                              static_cast<u64>(piece->nodeid), foundation::IdKind::Actor});
    }
    // The zone comes in on the level's own piece. A piece no kit has placed yet goes where this one is placed; the zone
    // follows its object.
    for (const auto& [piece, from] : zoneless) {
        if (!from->scene_node) continue;
        if (!shape_keys) {
            Result<ShapeKeyPool> pool = shape_key_pool(target, data.co_loaded_shape_keys);
            if (!pool.has_value()) return forward<KitPlan>(pool);
            shape_keys = std::move(pool.value());
        }
        const u64 nodeid = static_cast<u64>(piece->nodeid);
        Result<model::SceneNode> made = kit_member_scene_node(*from->scene_node, source_shapes.value().at(static_cast<u64>(from->nodeid)), nodeid, *shape_keys);
        if (!made.has_value()) return forward<KitPlan>(made);
        std::optional<model::SceneNode>        node = std::move(made.value());
        std::vector<model::ComponentInstance> components = piece->components;
        const Status carried = carry_root_shapes(source, kit.root_shapes, nodeid, node, components, *shape_keys);
        if (!carried.ok()) return Result<KitPlan>(std::vector<Diagnostic>(carried.diagnostics().begin(), carried.diagnostics().end()));
        std::vector<Result<AuthoredCommand>> steps;
        if (!recorded) {
            Trs to = piece->transform;
            to.rot = place_rotation(place, from->transform.rot);
            to.pos = place_point(place, from->transform.pos);
            steps.push_back(author_set_transform(piece->id, piece->nodeid, to, piece->transform));
        }
        steps.push_back(author_set_scene_node(piece->id, piece->nodeid, std::move(node), piece->scene_node, label));
        for (std::size_t c = 0; c < components.size(); ++c) {   // a zone that took a new key is named by it
            const model::ComponentInstance& was = piece->components[c];
            for (std::size_t f = 0; f < was.fields.size(); ++f) {
                const model::FieldValue& next = components[c].fields[f].second;
                if (held_u64(next) == held_u64(was.fields[f].second)) continue;
                steps.push_back(author_set_field(piece->id, piece->nodeid, was.system, was.instance_name, was.fields[f].first, next, was.fields[f].second, label));
            }
        }
        for (Result<AuthoredCommand>& step : steps) {
            if (!step.has_value()) return forward<KitPlan>(step);
            parts.push_back(std::move(step.value()));
        }
    }
    if (actors.empty() && aliases.empty() && parts.empty() && grafts.empty() && slot_takes.empty()) {
        return refuse_kit<KitPlan>("KIT.NOTHING_TO_ADD", nothing_to_add_message(kit_called(kit), plan.skipped, held_roles), kit.key);
    }
    if (clash && (!actors.empty() || !aliases.empty())) {
        // Refuse only what the engine would refuse to load: rules model::validate reports that the level did
        // not already break.
        Result<AuthoredCommand> trial = author_insert_kit_actors(target, actors, table_states, label, aliases);
        if (!trial.has_value()) return forward<KitPlan>(trial);
        std::set<std::pair<std::string, std::string>> already_broken;
        const Status before_status = model::validate(target);
        for (const Diagnostic& d : before_status.diagnostics()) already_broken.insert({d.code, d.subject});
        model::Document after = target;
        model::CommandStack probe(after);
        probe.apply(std::move(trial.value().command));
        std::vector<Diagnostic> unloadable;
        const Status after_status = model::validate(after);
        for (const Diagnostic& d : after_status.diagnostics()) {
            if (d.severity == Severity::Blocking && !already_broken.contains({d.code, d.subject})) unloadable.push_back(d);
        }
        if (!unloadable.empty()) {
            unloadable.insert(unloadable.begin(), kit_diagnostic(Severity::Blocking, "KIT.MODE_CLASH", "The " + kit_called(kit) + " kit's "
                              "members would leave this " + level_mode + " level in a state the game refuses to load.", kit.key));
            return Result<KitPlan>(std::move(unloadable));
        }
        std::string text = "This level keeps its " + level_mode + " rules; the " + kit_called(kit) + " kit is made for " + kit_mode + " levels.";
        if (!skipped_rules.empty()) text += " Not added: " + joined(skipped_rules) + ".";
        if (!mode_bound_members.empty()) {
            text += " Added, but they only work under " + kit_mode + " rules: " + joined(mode_bound_members) + ".";
        }
        plan.notes.push_back({Severity::Warning, "KIT.MODE_CLASH", text, kit.key, {}});
    }
    // A graft and the members both add script rows, and entering rows can shift the level's. A graft keeps every
    // actor id, so the grafts go first, each written against the level with the ones before it in, and the
    // members are written against the result.
    std::optional<model::Document> grafted_level;
    std::optional<model::CommandStack> grafted_stack;
    const auto stage_on_level = [&](u64 host, const auto& author) -> Result<AuthoredCommand> {
        if (!grafted_level) {
            grafted_level.emplace(target);
            grafted_stack.emplace(*grafted_level);
        }
        const model::Actor* piece = model::find_actor_by_nodeid(*grafted_level, static_cast<ActorNameHash>(host));
        if (piece == nullptr) {
            return refuse_about<AuthoredCommand>("KIT.HOST_CLASH", "The level's host " + actor_called(host) + " is gone.", host,
                                                 foundation::IdKind::Actor);
        }
        Result<AuthoredCommand> made = author(piece->id);
        if (!made.has_value()) return made;
        // A command reads the document it was written against when it runs, and the copy is gone by then.
        Result<AuthoredCommand> on_target = rebind_into(made.value().entry, target);
        if (on_target.has_value()) grafted_stack->apply(std::move(made.value().command));
        return on_target;
    };
    for (const auto& [host, donor] : grafts) {
        Result<AuthoredCommand> step = stage_on_level(host, [&](ActorId id) { return author_graft_rows(*grafted_level, id, donor, label); });
        if (!step.has_value()) return forward<KitPlan>(step);
        parts.push_back(std::move(step.value()));
    }
    for (auto& [host, row] : slot_takes) {
        Result<AuthoredCommand> step = stage_on_level(host, [&](ActorId id) { return author_replace_component(*grafted_level, id, row, label); });
        if (!step.has_value()) return forward<KitPlan>(step);
        parts.push_back(std::move(step.value()));
    }
    if (!actors.empty() || !aliases.empty()) {
        Result<AuthoredCommand> members_cmd = author_insert_kit_actors(grafted_level ? *grafted_level : target, std::move(actors), table_states,
                                                                       label, aliases, &tables_so_far);
        if (!members_cmd.has_value()) return forward<KitPlan>(members_cmd);
        if (grafted_level) {
            members_cmd = rebind_into(members_cmd.value().entry, target);
            if (!members_cmd.has_value()) return forward<KitPlan>(members_cmd);
        }
        parts.push_back(std::move(members_cmd.value()));
    }
    for (const UnsetLink& link : unset_links) {
        const auto to = placed_as.find(link.stock);
        if (to == placed_as.end()) continue;
        model::FieldValue relinked = link.value;
        set_u64(relinked, to->second);
        Result<AuthoredCommand> set = author_set_field(link.actor->id, link.actor->nodeid, link.row->system, link.row->instance_name,
                                                       link.field, relinked, link.value, label);
        if (!set.has_value()) return forward<KitPlan>(set);
        parts.push_back(std::move(set.value()));
    }
    Result<std::vector<AuthoredCommand>> scene = kit_scene_rows_step(source, kit.scene_rows, placed);
    if (!scene.has_value()) return forward<KitPlan>(scene);
    for (AuthoredCommand& c : scene.value()) parts.push_back(std::move(c));

    // Last, so one undo removes the members, scene rows and the level's facts together (KR6).
    Result<KitFacts> kit_facts = kit_level_facts_step(target, kit, {settled_mode, plan.instance, current_parent, map_name}, label);
    if (!kit_facts.has_value()) return forward<KitPlan>(kit_facts);
    parts.push_back(std::move(kit_facts.value().cmd));
    plan.notes.insert(plan.notes.end(), kit_facts.value().notes.begin(), kit_facts.value().notes.end());
    Result<AuthoredCommand> compound = author_compound(std::move(parts), label);
    if (!compound.has_value()) return forward<KitPlan>(compound);
    plan.cmd = std::move(compound.value());
    return Result<KitPlan>(std::move(plan));
}

}  // namespace echo::persist
