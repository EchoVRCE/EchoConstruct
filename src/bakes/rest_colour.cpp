#include <echo/bakes/rest_colour.hpp>

#include <echo/codecs/emitters.hpp>

#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace echo::bakes {
namespace {

// The client's init thread (the R15NetIsDedicated false branch) evaluates expression_6dcc62c5
// (in script_38965d90ab25e230): team_index == team1 ? orange_color_linear : blue_color_linear.
// SetInstanceModelColor then puts the colour on the active row (a goal without a lowspec
// row takes its own path) at the node's colorspace port, which script_colour_space reads.
// Inputs are matched the way script_set_variable matches, by name or by id.
struct ScriptVar {
    u64 name;
    u64 id;
};
constexpr ScriptVar kTeamIndex{0x4AE9BC048AB4769Aull, 0x32BE91122BFAD631ull};
constexpr ScriptVar kTeam1Colour{0x1FC53FD76C1C3B72ull, 0x63ECCD4E7EACD434ull};
constexpr ScriptVar kOtherTeamColour{0xC38B7DB78AE4F8BAull, 0x6EB5C1132AA88665ull};
constexpr u32 kNetTeam0 = 0;   // R15NetTeams exposes team0..team4
constexpr u32 kNetTeam1 = 1;
constexpr std::array<f32, 4> kTeam1ColourDefault{0.904f, 0.1968f, 0.0266f, 1.0f};
constexpr std::array<f32, 4> kOtherTeamColourDefault{0.0163f, 0.5009f, 0.90495f, 1.0f};

u64 u64_of(const model::FieldValue* value) {
    if (value == nullptr) return 0;
    if (const auto* n = std::get_if<u64>(&value->v)) return *n;
    if (const auto* s = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*s);
    return 0;
}

// A zero hash in `var` is one not recovered; it matches nothing.
bool names_var(const model::FieldValue* id, const model::FieldValue* name, ScriptVar var) {
    return (var.name != 0 && u64_of(name) == var.name) || (var.id != 0 && u64_of(id) == var.id);
}

struct OverrideFields {
    bool ok{};
    model::NestedFieldRef int_id, int_name, int_value;
    model::NestedFieldRef real4_id, real4_name, real4_value[4];
};

const OverrideFields& override_fields() {
    static const OverrideFields fields = [] {
        OverrideFields out;
        const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
        if (static_cast<u64>(script) == 0) return out;
        const auto take = [&](std::string_view table, std::string_view name, model::NestedFieldRef& slot) {
            Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(script, table, name);
            if (!ref.ok()) return false;
            slot = ref.value();
            return true;
        };
        out.ok = take("intdata", "id", out.int_id) && take("intdata", "name", out.int_name)
                 && take("intdata", "value", out.int_value) && take("real4data", "id", out.real4_id)
                 && take("real4data", "name", out.real4_name) && take("real4data", "val_x", out.real4_value[0])
                 && take("real4data", "val_y", out.real4_value[1]) && take("real4data", "val_z", out.real4_value[2])
                 && take("real4data", "val_w", out.real4_value[3]);
        return out;
    }();
    return fields;
}

// The launch tube. cea83dc6's client init thread sets e32dc7d9 = team_index == team0 ? 1c97053a
// : team_index == team1 ? 8935ab55 : cd9834f8 (defaults from its initialize_graph). 39978d1a on the same
// actor reads e32dc7d9 (EXTERNALSCRIPTREAL4) into SetInstanceModelColor at colorspace 0, on the
// tube-mouth rows of the actor its variable 336100362FC4BBA2 names.
constexpr u64 kTubeColourScript = 0xCEA83DC626035076ull;
constexpr u64 kTubeMouthScript = 0x39978D1ADD3719DBull;
constexpr ScriptVar kTubeTeamIndex{0, 0x67EF92447EAE8535ull};
constexpr ScriptVar kTubeTeam0Colour{0x1C97053A2DE38206ull, 0};
constexpr ScriptVar kTubeTeam1Colour{0x8935AB550E26CAEEull, 0};
constexpr ScriptVar kTubeOtherColour{0xCD9834F8D45D9FBAull, 0};
constexpr ScriptVar kTubeMouthActor{0x336100362FC4BBA2ull, 0};
constexpr u32 kTubeTeamIndexDefault = 2;
constexpr std::array<f32, 4> kTubeTeam0ColourDefault{0.08f, 0.54f, 1.0f, 1.0f};
constexpr std::array<f32, 4> kTubeTeam1ColourDefault{1.0f, 0.3f, 0.098f, 1.0f};
constexpr std::array<f32, 4> kTubeOtherColourDefault{1.0f, 0.184f, 0.25f, 1.0f};
// Arena's eight rings per tube sit on its axis, 0.15 to 8.5 m from the scripted actor.
constexpr f32 kTubeAxisTolerance = 0.05f;
constexpr f32 kTubeRingReach = 10.0f;

struct ActorVarFields {
    bool ok{};
    model::FieldRef scriptasset;
    model::NestedFieldRef id, name, actor;
};

const ActorVarFields& actor_var_fields() {
    static const ActorVarFields fields = [] {
        ActorVarFields out;
        const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
        if (static_cast<u64>(script) == 0) return out;
        Result<model::FieldRef> asset = model::FieldAccess::resolve(script, "scriptasset");
        Result<model::NestedFieldRef> id = model::NestedAccess::resolve(script, "actordata", "id");
        Result<model::NestedFieldRef> name = model::NestedAccess::resolve(script, "actordata", "name");
        Result<model::NestedFieldRef> actor = model::NestedAccess::resolve(script, "actordata", "actor_name");
        if (!asset.ok() || !id.ok() || !name.ok() || !actor.ok()) return out;
        out = {true, asset.value(), id.value(), name.value(), actor.value()};
        return out;
    }();
    return fields;
}

u32 int_var(const model::ComponentInstance& script, ScriptVar var, u32 value) {
    const OverrideFields& f = override_fields();
    if (!f.ok) return value;
    const auto ids = model::NestedAccess::read(script, f.int_id);
    const auto names = model::NestedAccess::read(script, f.int_name);
    const auto values = model::NestedAccess::read(script, f.int_value);
    for (std::size_t r = 0; r < values.size(); ++r)
        if (names_var(ids[r], names[r], var)) value = static_cast<u32>(u64_of(values[r]));
    return value;
}

std::array<f32, 4> real4_var(const model::ComponentInstance& script, ScriptVar var, std::array<f32, 4> value) {
    const OverrideFields& f = override_fields();
    if (!f.ok) return value;
    const auto ids = model::NestedAccess::read(script, f.real4_id);
    const auto names = model::NestedAccess::read(script, f.real4_name);
    std::array<std::vector<const model::FieldValue*>, 4> channels;
    for (int k = 0; k < 4; ++k) channels[k] = model::NestedAccess::read(script, f.real4_value[k]);
    for (std::size_t r = 0; r < names.size(); ++r) {
        if (!names_var(ids[r], names[r], var)) continue;
        for (int k = 0; k < 4; ++k) {
            const f32* channel = channels[k][r] != nullptr ? std::get_if<f32>(&channels[k][r]->v) : nullptr;
            if (channel != nullptr) value[k] = *channel;
        }
    }
    return value;
}

struct ColourVar {
    ScriptVar          var;
    std::array<f32, 4> fallback;   // the script's own default, used when no override row names it
};

// The REAL4 the tube's current team index selects (cea83dc6's init thread).
ColourVar tube_team_var(const model::ComponentInstance& script) {
    const u32 team_index = int_var(script, kTubeTeamIndex, kTubeTeamIndexDefault);
    if (team_index == kNetTeam0) return {kTubeTeam0Colour, kTubeTeam0ColourDefault};
    if (team_index == kNetTeam1) return {kTubeTeam1Colour, kTubeTeam1ColourDefault};
    return {kTubeOtherColour, kTubeOtherColourDefault};
}

// The REAL4 the goal's team index selects (expression_6dcc62c5); with no override row the index is team0.
ColourVar goal_team_var(const model::ComponentInstance& script, bool* team_overridden) {
    if (team_overridden != nullptr) *team_overridden = false;
    u32 team_index = 0;
    const OverrideFields& f = override_fields();
    if (f.ok && !perf::mutant("goal_team_override_ignored")) {
        const auto ids = model::NestedAccess::read(script, f.int_id);
        const auto names = model::NestedAccess::read(script, f.int_name);
        const auto values = model::NestedAccess::read(script, f.int_value);
        for (std::size_t r = 0; r < values.size(); ++r) {
            if (!names_var(ids[r], names[r], kTeamIndex)) continue;
            team_index = static_cast<u32>(u64_of(values[r]));
            if (team_overridden != nullptr) *team_overridden = true;
        }
    }
    return team_index == kNetTeam1 ? ColourVar{kTeam1Colour, kTeam1ColourDefault} : ColourVar{kOtherTeamColour, kOtherTeamColourDefault};
}

constexpr ScriptVar kColourVars[] = {kTeam1Colour, kOtherTeamColour, kTubeTeam0Colour, kTubeTeam1Colour, kTubeOtherColour};

constexpr ScriptColorspaceRow kColorspaceRows[] = {
#include "script_colorspace.inc"
};

constexpr ScriptColourSpace space_of(u32 colorspace) { return colorspace == 0 ? ScriptColourSpace::Linear : ScriptColourSpace::Gamma; }

// A script whose nodes are not in the table takes the corpus's usual port value, 0 (112 of 130 nodes).
ScriptColourSpace known_space(u64 script_asset) { return script_colour_space(script_asset).value_or(ScriptColourSpace::Linear); }

// The launch tubes (the actors carrying both scripts) and, by nodeid, the props each one colours.
struct TubeMembers {
    std::vector<std::pair<const model::Actor*, const model::ComponentInstance*>> tubes;   // actor, colour script
    std::unordered_map<u64, std::size_t> member_of;
};

TubeMembers tube_members(const model::Document& doc) {
    TubeMembers out;
    const ActorVarFields& f = actor_var_fields();
    if (!f.ok) return out;
    const CsNameHash script_system = codecs::system_of_type("CScriptCRWin10");
    std::vector<const model::Actor*> unscripted_roots;
    for (const model::Actor& actor : doc.actors) {
        const model::ComponentInstance* colour_script = nullptr;
        const model::ComponentInstance* mouth_script = nullptr;
        bool scripted = false;
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != script_system) continue;
            scripted = true;
            const u64 asset = u64_of(model::FieldAccess::read(c, f.scriptasset));
            if (asset == kTubeColourScript) colour_script = &c;
            if (asset == kTubeMouthScript) mouth_script = &c;
        }
        if (!scripted && !actor.parent) unscripted_roots.push_back(&actor);
        if (colour_script == nullptr || mouth_script == nullptr) continue;
        const std::size_t tube = out.tubes.size();
        const auto ids = model::NestedAccess::read(*mouth_script, f.id);
        const auto names = model::NestedAccess::read(*mouth_script, f.name);
        const auto targets = model::NestedAccess::read(*mouth_script, f.actor);
        for (std::size_t r = 0; r < targets.size(); ++r)
            if (names_var(ids[r], names[r], kTubeMouthActor)) out.member_of[u64_of(targets[r])] = tube;
        out.tubes.emplace_back(&actor, colour_script);
    }
    // [I] No script reaches the rings (unscripted actors on the tube's axis), yet the game draws them
    // in their tube's colour, so they take the mouth's.
    for (const model::Actor* actor : unscripted_roots) {
        const Vec3 p = actor->transform.pos;
        for (std::size_t tube = 0; tube < out.tubes.size(); ++tube) {
            const Vec3 at = out.tubes[tube].first->transform.pos;
            if (std::fabs(p.x - at.x) > kTubeAxisTolerance || std::fabs(p.y - at.y) > kTubeAxisTolerance
                || std::fabs(p.z - at.z) > kTubeRingReach)
                continue;
            out.member_of.try_emplace(static_cast<u64>(actor->nodeid), tube);
            break;
        }
    }
    return out;
}

const model::ComponentInstance* goal_script_of(const model::Actor& actor) {
    const ActorVarFields& f = actor_var_fields();
    if (!f.ok) return nullptr;
    const CsNameHash script_system = codecs::system_of_type("CScriptCRWin10");
    for (const model::ComponentInstance& c : actor.components)
        if (c.system == script_system && u64_of(model::FieldAccess::read(c, f.scriptasset)) == codecs::kGoalScriptAsset) return &c;
    return nullptr;
}

}  // namespace

std::unordered_map<u64, std::array<f32, 4>> tube_rest_colours(const model::Document& doc) {
    const TubeMembers members = tube_members(doc);
    const ScriptColourSpace tube_space = known_space(kTubeMouthScript);
    std::vector<std::array<f32, 4>> tube_colour;
    tube_colour.reserve(members.tubes.size());
    for (const auto& [actor, script] : members.tubes) {
        const ColourVar selected = tube_team_var(*script);
        tube_colour.push_back(script_instance_colour(tube_space, real4_var(*script, selected.var, selected.fallback)));
    }
    std::unordered_map<u64, std::array<f32, 4>> colours;
    colours.reserve(members.member_of.size());
    for (const auto& [nodeid, tube] : members.member_of) colours.emplace(nodeid, tube_colour[tube]);
    return colours;
}

std::array<f32, 4> goal_rest_colour(const model::ComponentInstance& script, bool* team_overridden) {
    const ColourVar selected = goal_team_var(script, team_overridden);
    return script_instance_colour(known_space(codecs::kGoalScriptAsset), real4_var(script, selected.var, selected.fallback));
}

std::span<const ScriptColorspaceRow> script_colorspace_rows() noexcept { return kColorspaceRows; }

std::optional<ScriptColourSpace> script_node_colour_space(u64 script_asset, u64 node) noexcept {
    if (perf::mutant("script_colorspace_default")) return ScriptColourSpace::Gamma;
    for (const ScriptColorspaceRow& row : kColorspaceRows)
        if (row.script == script_asset && row.node == node) return space_of(row.colorspace);
    return std::nullopt;
}

std::optional<ScriptColourSpace> script_colour_space(u64 script_asset) noexcept {
    if (perf::mutant("script_colorspace_default")) return ScriptColourSpace::Gamma;
    std::optional<ScriptColourSpace> space;
    for (const ScriptColorspaceRow& row : kColorspaceRows) {
        if (row.script != script_asset) continue;
        if (space && *space != space_of(row.colorspace)) return std::nullopt;
        space = space_of(row.colorspace);
    }
    return space;
}

std::array<f32, 4> script_instance_colour(ScriptColourSpace space, std::array<f32, 4> stored) noexcept {
    if (space == ScriptColourSpace::Linear) stored[3] = -std::max(stored[3], 0.f);
    return stored;
}

ScriptVarNames script_var_names(u64 variable) noexcept {
    for (const ScriptVar& known : kColourVars)
        if (variable != 0 && (known.name == variable || known.id == variable)) return {known.name, known.id};
    return {variable, 0};
}

bool script_var_row_matches(const model::FieldValue* row_id, const model::FieldValue* row_name, u64 variable) {
    if (variable == 0) return false;
    for (const ScriptVar& known : kColourVars)
        if (known.name == variable || known.id == variable) return names_var(row_id, row_name, known);
    return names_var(row_id, row_name, ScriptVar{variable, variable});
}

std::optional<ScriptColourSite> script_colour_site(const model::Document& doc, const model::Actor& actor) {
    if (const model::ComponentInstance* goal = goal_script_of(actor)) {
        const ColourVar selected = goal_team_var(*goal, nullptr);
        return ScriptColourSite{{actor.id, goal->instance_name, selected.var.name, known_space(codecs::kGoalScriptAsset)},
                                real4_var(*goal, selected.var, selected.fallback), ScriptColourKind::Goal};
    }
    const TubeMembers members = tube_members(doc);
    const auto member = members.member_of.find(static_cast<u64>(actor.nodeid));
    if (member == members.member_of.end()) return std::nullopt;
    const auto& [tube, script] = members.tubes[member->second];
    const ColourVar selected = tube_team_var(*script);
    return ScriptColourSite{{tube->id, script->instance_name, selected.var.name, known_space(kTubeMouthScript)},
                            real4_var(*script, selected.var, selected.fallback), ScriptColourKind::LaunchTube};
}

std::vector<ActorId> script_colour_members(const model::Document& doc, const ScriptVarRef& var) {
    std::vector<ActorId> members;
    const model::Actor* owner = model::find_actor(doc, var.actor);
    const model::ComponentInstance* goal = owner != nullptr ? goal_script_of(*owner) : nullptr;
    if (goal != nullptr && goal->instance_name == var.component) {
        members.push_back(var.actor);
        return members;
    }
    const TubeMembers tubes = tube_members(doc);
    for (const model::Actor& a : doc.actors) {
        const auto member = tubes.member_of.find(static_cast<u64>(a.nodeid));
        if (member == tubes.member_of.end()) continue;
        const auto& [tube_actor, script] = tubes.tubes[member->second];
        if (tube_actor->id == var.actor && script->instance_name == var.component) members.push_back(a.id);
    }
    return members;
}

std::vector<const model::ComponentInstance*> colour_rows(const model::Actor& actor) {
    const CsNameHash static_row = codecs::static_instance_system();
    const CsNameHash instance_row = codecs::system_of_type("CInstanceModelCRWin10");
    std::vector<const model::ComponentInstance*> rows;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system == static_row) rows.push_back(&c);
        if (c.system == instance_row && static_cast<u64>(c.instance_name) != codecs::kLowspecInstanceModelRow) rows.push_back(&c);
    }
    return rows;
}

std::array<f32, 3> instance_colour_term(const std::array<f32, 4>& colour) noexcept {
    std::array<f32, 3> out{};
    for (int k = 0; k < 3; ++k)
        out[k] = colour[3] < 0.f ? colour[k] : std::pow(std::clamp(colour[k], 0.f, 1.f), 2.2f);
    return out;
}

}  // namespace echo::bakes
