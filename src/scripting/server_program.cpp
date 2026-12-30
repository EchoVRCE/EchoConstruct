#include <echo/scripting/server_program.hpp>

#include "codegen_internal.hpp"

#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <regex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace echo::script {
namespace {

constexpr ComponentValue kComponentValues[] = {
    {"R15NetExplosionExpression", "neardamageradius", "CR15NetExplosionCR", "neardamageradius", "r"},
    {"R15NetActivateExplosionNode", "*", "CR15NetExplosionCR", "neardamageradius", "r"},
    {"R15NetActivateExplosionNode", "*", "CR15NetExplosionCR", "fardamageradius", "r"},
    {"R15NetActivateExplosionNode", "*", "CR15NetExplosionCR", "neardamage", "r"},
    {"R15NetActivateExplosionNode", "*", "CR15NetExplosionCR", "fardamage", "r"},
    {"R15NetActivateExplosionNode", "*", "CR15NetExplosionCR", "damagefalloffexponent", "r"},
    {"R15NetActivateExplosionNode", "*", "CR15NetExplosionCR", "ownerdamagemodifier", "r"},
    {"R15NetActivateExplosionNode", "*", "CR15NetExplosionCR", "component_flags", "i"},
    {"R15NetQueryExplosionNode", "*", "CR15NetExplosionCR", "neardamageradius", "r"},
    {"R15NetQueryExplosionNode", "*", "CR15NetExplosionCR", "fardamageradius", "r"},
    {"R15NetQueryExplosionNode", "*", "CR15NetExplosionCR", "neardamage", "r"},
    {"R15NetQueryExplosionNode", "*", "CR15NetExplosionCR", "fardamage", "r"},
    {"R15NetQueryExplosionNode", "*", "CR15NetExplosionCR", "damagefalloffexponent", "r"},
    {"R15NetAlignmentExpression", "output", "CR15TeamCR", "teammembership", "i"},
    {"R15NetAlignmentExpression", "output", "CTeamCR", "teammembership", "i"},
    {"R15NetIsOnAlignmentExpression", "output", "CR15TeamCR", "teammembership", "i"},
    {"R15NetIsOnAlignmentExpression", "output", "CTeamCR", "teammembership", "i"},
    {"R15NetOnSameAlignmentExpression", "output", "CR15TeamCR", "teammembership", "i"},
    {"R15NetOnSameAlignmentExpression", "output", "CTeamCR", "teammembership", "i"},
    {"R15AlignmentSwitchNode", "*", "CR15TeamCR", "teammembership", "i"},
    {"R15AlignmentSwitchNode", "*", "CTeamCR", "teammembership", "i"},
    {"ActorHasTagExpression", "output", "CR15TagCR", "tags", "s[]"},
    {"ActorHasTagExpression", "output", "CTagCR", "tags", "s[]"},
    {"R15MaxHealthExpression", "output", "CR15NetDamageableCR", "maxhealth", "r"},
    {"R15MaxShieldExpression", "output", "CR15NetDamageableCR", "maxshield", "r"},
    {"R15NetDamageableExpression", "maxhealth", "CR15NetDamageableCR", "maxhealth", "r"},
    {"R15NetDamageableExpression", "maxshield", "CR15NetDamageableCR", "maxshield", "r"},
    {"R15NetGunTypeExpression", "output", "CR15NetGunCR", "type", "s"},
    {"AmbientSoundExpression", "loddistance", "CAmbientSoundCR", "loddistance", "r"},
    {"PhysicsExpression", "mass", "CPhysicsCR", "initmass", "r", 0x200},
    {"PhysicsExpression", "priority", "CPhysicsCR", "initpriority", "r", 0x100},
    {"R15PositionConstraintParentToChildOffsetExpression", "output", "CR15PositionConstraintCR", "parenttochildoffset", "v"},
    {"ModelTransformShapeCountExpression", "transforms", "CModelCR", "transformshapes", "i"},
    {"R15NetHealBubbleActivateNode", "*", "CR15NetHealBubbleCR", "healamount", "r"},
    {"R15NetHealBubbleActivateNode", "*", "CR15NetHealBubbleCR", "duration", "r"},
    {"R15NetHealBubbleActivateNode", "*", "CR15NetHealBubbleCR", "radius", "r"},
    {"R15NetHealBubbleActivateNode", "*", "CR15NetHealBubbleCR", "selfhealmultiplier", "r"},
    {"R15NetHealRadiusExpression", "output", "CR15NetHealBubbleCR", "radius", "r"},
    {"R15NetSensorPingNode", "*", "CR15NetSensorCR", "minradius", "r"},
    {"R15NetSensorPingNode", "*", "CR15NetSensorCR", "maxradius", "r"},
    {"R15NetSensorPingNode", "*", "CR15NetSensorCR", "growthduration", "r"},
    {"R15NetSensorTargetIsDetectedExpression", "*", "CR15NetSensorCR", "persistent", "i"},
    {"R15NetSensorTargetIsDetectedExpression", "*", "CR15NetSensorCR", "maxradius", "r"},
    {"R15NetSensorRadiusExpression", "output", "CR15NetSensorCR", "persistent", "i"},
    {"R15NetSensorRadiusExpression", "output", "CR15NetSensorCR", "minradius", "r"},
    {"R15NetSensorRadiusExpression", "output", "CR15NetSensorCR", "maxradius", "r"},
    {"R15NetSensorRadiusExpression", "output", "CR15NetSensorCR", "growthduration", "r"},
    {"R15PositionConstraintSetParentNode", "*", "CR15PositionConstraintCR", "component_flags", "i"},
    {"R15PositionConstraintSetParentToChildOffsetNode", "*", "CR15PositionConstraintCR", "component_flags", "i"},
    {"R15PositionConstraintParentToChildOffsetExpression", "output", "CR15PositionConstraintCR", "component_flags", "i"},
    {"R15PositionConstraintCurrentParentToChildOffsetExpression", "output", "CR15PositionConstraintCR", "component_flags", "i"},
    {"R15LinearPositionConstraintLockToPosNode", "*", "CR15LinearPositionConstraintCR", "component_flags", "i"},
    {"R15LinearPositionConstraintLockToPosNode", "*", "CR15LinearPositionConstraintCR", "startposition", "v"},
    {"R15LinearPositionConstraintLockToPosNode", "*", "CR15LinearPositionConstraintCR", "endposition", "v"},
    {"R15LinearPositionConstraintLockToPosNode", "*", "CR15LinearPositionConstraintCR", "startprogress", "r"},
    {"R15LinearConstraintInteractLockToPosNode", "*", "CR15LinearPositionConstraintCR", "component_flags", "i"},
    {"R15LinearConstraintInteractLockToPosNode", "*", "CR15LinearPositionConstraintCR", "startposition", "v"},
    {"R15LinearConstraintInteractLockToPosNode", "*", "CR15LinearPositionConstraintCR", "endposition", "v"},
    {"R15LinearConstraintInteractLockToPosNode", "*", "CR15LinearPositionConstraintCR", "startprogress", "r"},
    {"R15LinearConstraintInteractUnlockNode", "*", "CR15LinearPositionConstraintCR", "component_flags", "i"},
    {"R15LinearConstraintInteractUnlockNode", "*", "CR15LinearPositionConstraintCR", "startposition", "v"},
    {"R15LinearConstraintInteractUnlockNode", "*", "CR15LinearPositionConstraintCR", "endposition", "v"},
    {"R15LinearConstraintInteractUnlockNode", "*", "CR15LinearPositionConstraintCR", "startprogress", "r"},
    {"R15LinearPositionConstraintUnlockNode", "*", "CR15LinearPositionConstraintCR", "component_flags", "i"},
    {"R15LinearPositionConstraintUnlockNode", "*", "CR15LinearPositionConstraintCR", "startposition", "v"},
    {"R15LinearPositionConstraintUnlockNode", "*", "CR15LinearPositionConstraintCR", "endposition", "v"},
    {"R15LinearPositionConstraintUnlockNode", "*", "CR15LinearPositionConstraintCR", "startprogress", "r"},
    {"R15NetSpawnpointExpression", "*", "CR15SpawnPointCR", "component_flags", "i"},
    {"R15NetSpawnpointExpression", "*", "CR15SpawnPointCR", "id", "i"},
    {"PhysicsExpression", "isstatic", "CPhysicsCR", "bodyflags", "i"},
    {"PhysicsExpression", "dynamic", "CPhysicsCR", "bodyflags", "i"},
    {"PhysicsExpression", "integrates", "CPhysicsCR", "bodyflags", "i"},
    {"PhysicsExpression", "centerofmass", "CPhysicsCR", "centerofmass", "v"},
    {"PhysicsBoundingBoxExpression", "*", "CPhysicsCR", "boxlow", "v"},
    {"PhysicsBoundingBoxExpression", "*", "CPhysicsCR", "boxhigh", "v"},
    {"R15NetChangePhysBodyTypeNode", "*", "CPhysicsCR", "bodyflags", "i"},
    {"R15NetChangePhysBodyTypeNode", "*", "CPhysicsCR", "bodytype", "i"},
    {"R15NetChangePhysBodyTypeNode", "*", "CPhysicsCR", "exclusionflags", "i"},
    {"R15PhysicsEnableExclusionMaskNode", "*", "CPhysicsCR", "bodyflags", "i"},
    {"R15PhysicsEnableExclusionMaskNode", "*", "CPhysicsCR", "bodytype", "i"},
    {"R15PhysicsEnableExclusionMaskNode", "*", "CPhysicsCR", "exclusionflags", "i"},
    {"PhysicsSetScaleNode", "*", "CPhysicsCR", "centerofmass", "v"},
    {"PhysicsSetScaleNode", "*", "CPhysicsCR", "initmass", "r", 0x200},
    {"ApplyRigidImpulseNode", "*", "CPhysicsCR", "initmass", "r", 0x200},
    {"ApplyRigidImpulseVectorNode", "*", "CPhysicsCR", "initmass", "r", 0x200},
    {"R15NetDamageablePropertiesExpression", "*", "CR15NetDamageableCR", "component_flags", "i"},
    {"R15NetDamageablePropertiesExpression", "*", "CR15NetDamageableCR", "maxhealth", "r"},
    {"R15NetDamageablePropertiesExpression", "*", "CR15NetDamageableCR", "maxshield", "r"},
    {"R15NetDamageablePropertiesExpression", "*", "CR15NetDamageableCR", "regenstartdelaytime", "r"},
    {"R15NetDamageablePropertiesExpression", "*", "CR15NetDamageableCR", "fullregenduration", "r"},
    {"R15NetDamageableRegenRateExpression", "*", "CR15NetDamageableCR", "maxhealth", "r"},
    {"R15NetDamageableRegenRateExpression", "*", "CR15NetDamageableCR", "fullregenduration", "r"},
    {"R15GunSpreadExpression", "*", "CR15NetGunCR", "spread", "r"},
};

constexpr u64 kLocalPlayer = 0x41d2d7311b3a020cULL;
constexpr u64 kNobody = ~u64{0};
constexpr u64 kPhysicsPart = 0x5B8CC538E22AD937ull;   // "ncaPhysics", the component with an object's walls
constexpr int kLocalExit = 0;   // R15NetLocalPlayerNode's exit `local` in the catalogue
constexpr std::size_t kMostParameters = 12, kMostExits = 256, kMostShuffleExits = 30, kMostText = 63, kDeepest = 64;
constexpr std::size_t kMostSteps = 16384, kMostValues = 32768;
constexpr std::string_view kTimelineAbort = "TimelineAbortNode";
constexpr u32         kMostThreads = 1024;

std::string hex16(u64 v) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string node_name(u32 id) {
    char b[9];
    std::snprintf(b, sizeof b, "%x", id);
    return b;
}

u64 function_hash(const GraphFunction& f) { return f.hash != 0 ? f.hash : static_cast<u64>(rad_hash(f.name)); }
u64 param_hash(const FunctionParamDecl& p) { return p.hash != 0 ? p.hash : static_cast<u64>(rad_hash(p.name)); }

constexpr const char* kStateMoments[] = {"enter", "exit", "update", "pause", "resume"};

// The function the game runs at that moment of a state; null: the script has none.
const GraphFunction* state_function(const NodeGraph& g, const ScriptState& s, std::string_view moment) {
    const u64  name = rad_hash_seeded(s.prefix, moment);
    const auto f = std::ranges::find_if(g.functions, [&](const GraphFunction& x) { return x.concurrency != 0 && (function_hash(x) == name || std::ranges::find(x.aliases, name) != x.aliases.end()); });
    return f == g.functions.end() ? nullptr : &*f;
}

// What a game step works on. Show and Own (the player's own screen, body and account) never need the server; Missed would,
// but no server can do it yet.
enum class Group : u8 { Flow, Show, Own, Role, NetVars, Objects, Physics, Match, Missed, Unknown };

Group find_group(std::string_view type) {
    static const std::unordered_map<std::string_view, Group> groups = [] {
        static const std::pair<Group, std::vector<std::string_view>> kinds[] = {
#include "server_step_kinds.inc"
        };
        std::unordered_map<std::string_view, Group> by_name;
        for (const auto& [group, names] : kinds) {
            for (const std::string_view name : names) by_name.emplace(name, group);
        }
        return by_name;
    }();
    const auto known = groups.find(type);
    return known == groups.end() ? Group::Unknown : known->second;
}

struct StepType {
    const NodeTypeInfo* info{};
    Group               group{Group::Flow};
    bool                keeps{};   // writes a list, blackboard or bit field other steps read
    bool                reads_kept{};
};

class StepTypes {
public:
    explicit StepTypes(const NodeCatalog& c) : catalog_(c) {}
    const NodeCatalog& catalog() const { return catalog_; }
    const StepType&    of(const std::string& type) {
        const auto [at, fresh] = types_.try_emplace(type);
        if (!fresh) return at->second;
        static const std::regex keeps("^EditBlackboard|List(Item)?Node$|^BitFieldSetBit");
        static const std::regex reads("Blackboard|List|BitField");
        StepType& t = at->second;
        t.info = catalog_.find(type);
        if (t.info == nullptr) {   // a step the import couldn't read
            static const NodeTypeInfo unread;
            t.info = &unread;
            t.group = Group::Unknown;
            return t;
        }
        const bool engine = (t.info->role == NodeRole::Bind || t.info->role == NodeRole::Expression) && t.info->module_class.empty();
        if (engine) t.group = find_group(type);
        t.keeps = engine && std::regex_search(type, keeps);
        t.reads_kept = engine && !t.keeps && std::regex_search(type, reads);
        return t;
    }
    Group group_of_class(std::string_view bind_class) const {
        const auto e = std::ranges::find(catalog_.entries(), bind_class, &NodeTypeInfo::bind_class);
        return e == catalog_.entries().end() || bind_class.empty() ? Group::Unknown : find_group(e->name);
    }

private:
    const NodeCatalog&                        catalog_;
    std::unordered_map<std::string, StepType> types_;
};

bool is_entry(NodeRole r) {
    return r == NodeRole::OnStart || r == NodeRole::OnInitialize || r == NodeRole::OnEvent || r == NodeRole::OnRun || r == NodeRole::FunctionEntry ||
           r == NodeRole::OnCheckpoint;
}
bool goes_on(NodeRole r) { return is_entry(r) || r == NodeRole::PassThrough || r == NodeRole::End; }

// While and Repeat do one round a frame, whatever is in them.
bool takes_time(const GraphNode& n, NodeRole r) {
    static const std::unordered_set<std::string_view> names = {"DelayNode", "RandomDelayNode", "WaitAFrameNode", "SyncNode", kTimelineAbort};
    return r == NodeRole::WaitUntil || r == NodeRole::WaitEvent || r == NodeRole::PlayTimeline || r == NodeRole::While || r == NodeRole::Repeat || names.contains(n.type);
}
// Held in a timeline, these do their work again in every frame: in their node functions in echovr.exe state 1 does nothing but
// go on to state 2, which does the work. In all others the work is done before state 2, which only waits.
bool acts_every_frame(std::string_view type) {
    static const std::unordered_set<std::string_view> names = {
        "EnableCollisionNode", "EventSetScaleNode", "R15AlignmentSwitchNode", "R15DeathReasonSwitchNode", "R15KillPlayerNode", "R15NetApplyLoadoutToActorNode",
        "R15NetGameTypeNode", "R15NetLocalPlayerNode", "R15NetLockLobbyNode", "R15NetResetTimeSinceHeldNode", "R15NetReturnToLobbyNode", "R15NetSaveLoadoutNode",
        "R15NetSendGameStatsToClientsNode", "R15ObjectiveNagConditionNode", "R15ResetGameNode", "R15SetMirrorPlayerRotationNode", "R15UpdateObjectiveNode",
        "TransformSetPositionNode", "TransformSetRotationNode", "TransformSetScaleNode"};
    return names.contains(type);
}
bool is_send(const GraphNode& n) { return n.type == "SendEventNode" || n.type == "SendEventGlobalNode" || n.type == kSendEventType; }
// The engine's own answers to "am I the server" and "am I a dedicated server": always yes where a program runs.
bool asks_for_server(const NodeTypeInfo& e, std::string_view port) {
    if ((e.role != NodeRole::Bind && e.role != NodeRole::Expression) || !e.module_class.empty()) return false;
    return port == "isserver" || port == "isdedicated" || port == "isdedicatedserver";
}
bool is_server_test(const GraphNode& n) { return n.type == "R15NetIsServerNode" || n.type == "R15NetIsDedicatedNode"; }

struct Link {
    int exit{};   // -1: a Play Timeline plays it
    u32 to{};
};

// The input a variable is read into: `actor.nodeid` is the object of `actor`, by its number alone.
std::string_view read_port(const VariableRead& r) {
    std::string_view port = r.port;
    if (port.ends_with(".nodeid")) port.remove_suffix(7);
    return port;
}

// Where codegen's funcdata struct puts a parameter of this kind (graph_commands.cpp's param_alignment).
u64 param_alignment(VarKind k) {
    switch (k) {
        case VarKind::Flag:
        case VarKind::String: return 1;
        case VarKind::Actor:
        case VarKind::Symbol:
        case VarKind::AssetElement: return 8;
        default: return 4;
    }
}

struct ParamPlace {
    u64         from{}, size{};
    std::size_t index{};
    VarKind     kind{};
};

std::vector<ParamPlace> param_places(const GraphFunction& f) {
    std::vector<ParamPlace> out;
    u64                     at = 0;
    for (std::size_t k = 0; k < f.params.size(); ++k) {
        const u64 size = detail::var_size(f.params[k].kind), align = param_alignment(f.params[k].kind);
        if (size == 0) break;   // the later offsets are unknown
        at = (at + align - 1) / align * align;
        out.push_back({at, size, k, f.params[k].kind});
        at += size;
    }
    return out;
}

// A graph with the lookups the cut and the writer need.
struct Index {
    Index(const NodeGraph& graph, StepTypes& types) : g(graph), step_types(types) {
        for (const GraphNode& n : g.nodes) {
            nodes.emplace(n.id, &n);
            type.emplace(n.id, &types.of(n.type));
        }
        const auto known = [&](u32 id) { return nodes.contains(id); };
        const auto link = [&](u32 from, int exit, u32 to) {
            if (!known(from) || !known(to)) return;
            outs[from].push_back({exit, to});
            before[to].push_back(from);
        };
        for (const ExecLink& l : g.links) link(l.from, known(l.from) ? exit_number(l.from, l.exit) : 0, l.to);
        for (const PlayLink& p : g.plays) link(p.from, -1, p.to);
        for (const DataLink& l : g.data) {
            if (known(l.from) && known(l.to)) data[l.to].push_back(&l);
        }
        for (const VariableRead& r : g.reads) reads[r.node].push_back(&r);
        for (const GraphVariable& v : g.variables) variables.emplace(v.name, &v);
        for (std::size_t k = 0; k < g.functions.size(); ++k) functions.emplace(g.functions[k].name, k);
        for (const GraphNode& n : g.nodes) {
            if (n.type == kCallFunctionType) {
                if (const GraphFunction* f = called(n)) callers[f->entry].push_back(n.id);
            }
        }
        for (std::size_t k = 0; k < g.functions.size(); ++k) {
            places.push_back(param_places(g.functions[k]));
            std::vector<u32>        todo{g.functions[k].entry};
            std::unordered_set<u32> seen;
            while (!todo.empty()) {
                const u32 id = todo.back();
                todo.pop_back();
                if (!known(id) || !seen.insert(id).second) continue;
                within[id].insert(k);
                for (const Link& l : rows(outs, id)) todo.push_back(l.to);
                for (const DataLink* l : rows(data, id)) todo.push_back(l->from);
            }
        }
    }

    // The input or output of function `f` that byte `offset` of its parameters belongs to.
    const ParamPlace* place(std::size_t f, u64 offset) const {
        const auto p = std::ranges::find_if(places[f], [&](const ParamPlace& x) { return offset >= x.from && offset < x.from + x.size; });
        return p == places[f].end() ? nullptr : &*p;
    }

    // The game leaves a step by an exit's name, and a script may number the names in any order; a program always has the
    // catalogue's numbers.
    int exit_number(u32 id, u32 exit) const {
        const std::vector<CatalogExit>& own = node(id).exits;
        const std::vector<CatalogExit>& listed = step(id).info->exits;
        const auto same = [&](const CatalogExit& x) { return std::ranges::find(listed, x.name_hash, &CatalogExit::name_hash); };
        const auto x = std::ranges::find(own, exit, &CatalogExit::ordinal);
        if (role(id) != NodeRole::Bind || x == own.end() || std::ranges::any_of(own, [&](const CatalogExit& o) { return same(o) == listed.end(); }))
            return static_cast<int>(exit);
        return static_cast<int>(same(*x)->ordinal);
    }

    const GraphNode& node(u32 id) const { return *nodes.at(id); }
    const StepType&  step(u32 id) const { return *type.at(id); }
    NodeRole         role(u32 id) const { return step(id).info->role; }
    template <class Map>
    static auto rows(const Map& map, u32 id) {
        const auto it = map.find(id);
        return it == map.end() ? typename Map::mapped_type{} : it->second;
    }
    const GraphFunction* called(const GraphNode& n) const {
        const auto it = functions.find(n.variable);
        return it == functions.end() ? nullptr : &g.functions[it->second];
    }
    const DataLink* wire(u32 id, std::string_view port) const {
        const auto it = data.find(id);
        if (it == data.end()) return nullptr;
        const auto l = std::ranges::find(it->second, port, [](const DataLink* d) -> std::string_view { return d->in_port; });
        return l == it->second.end() ? nullptr : *l;
    }
    const VariableRead* read(u32 id, std::string_view port) const {
        const auto it = reads.find(id);
        if (it == reads.end()) return nullptr;
        const auto r = std::ranges::find(it->second, port, [](const VariableRead* v) { return read_port(*v); });
        return r == it->second.end() ? nullptr : *r;
    }
    bool           fed(u32 id, std::string_view port) const { return wire(id, port) != nullptr || read(id, port) != nullptr; }
    const Literal* literal(u32 id, const std::string& port) const {
        const auto& lits = node(id).literals;
        const auto  it = lits.find(port);
        return it == lits.end() ? nullptr : &it->second;
    }
    u64 setting(u32 id, const std::string& port, u64 other = 0) const {
        const Literal* l = literal(id, port);
        return l == nullptr ? other : l->bits;
    }
    // A set input's bits, 0 when nothing sets it, nullopt when it is worked out while the script runs.
    std::optional<u64> number(u32 id, std::initializer_list<const char*> ports) const {
        for (const char* p : ports) {
            if (fed(id, p) || literal(id, std::string(p) + ".fparam") != nullptr) return std::nullopt;
            if (const Literal* l = literal(id, p)) return l->bits;
        }
        return 0;
    }
    // The number of the exit taken when the answer is yes, and when it is no.
    std::pair<int, int> yes_no(u32 id) const {
        const auto& exits = node_exits(node(id), *step(id).info);
        const auto  named = [&](u64 hash) {
            const auto x = std::ranges::find(exits, hash, &CatalogExit::name_hash);
            return x == exits.end() ? -1 : static_cast<int>(x->ordinal);
        };
        const int yes = named(kBranchTrueHash), no = named(kBranchFalseHash);
        std::pair<int, int> out{yes >= 0 ? yes : no == 0 ? 1 : 0, no >= 0 ? no : yes == 0 ? 1 : yes < 0 ? 1 : 0};
        if (node(id).type == kBranchType && setting(id, "negate") != 0) std::swap(out.first, out.second);
        return out;
    }
    // Every node reached from `from` by steps, played clips and called functions; `from` itself only by a circle.
    std::vector<u32> reach(const std::vector<u32>& from) const {
        std::vector<u32>        todo = from, found;
        std::unordered_set<u32> seen;
        while (!todo.empty()) {
            const u32 id = todo.back();
            todo.pop_back();
            if (!nodes.contains(id) || !seen.insert(id).second) continue;
            found.push_back(id);
            for (const Link& l : rows(outs, id)) todo.push_back(l.to);
            if (node(id).type != kCallFunctionType) continue;
            if (const GraphFunction* f = called(node(id))) todo.push_back(f->entry);
        }
        return found;
    }

    const NodeGraph&                                            g;
    StepTypes&                                                  step_types;
    std::map<u32, const GraphNode*>                             nodes;
    std::unordered_map<u32, const StepType*>                    type;
    std::unordered_map<u32, std::vector<Link>>                  outs;
    std::unordered_map<u32, std::vector<u32>>                   before, callers;
    std::unordered_map<u32, std::vector<const DataLink*>>       data;
    std::unordered_map<u32, std::vector<const VariableRead*>>   reads;
    std::map<std::string, const GraphVariable*, std::less<>>    variables;
    std::map<std::string, std::size_t, std::less<>>             functions;
    std::vector<std::vector<ParamPlace>>                        places;   // by function
    std::unordered_map<u32, std::set<std::size_t>>              within;   // node -> the functions whose body reaches it
};

// Who runs a node: the server only, the players' games only, or both.
enum class Side : u8 { None, Server, Player, Both };

// What a yes/no value says about where it is asked. Never: this answer can't come.
enum class Says : u8 { Nothing, Server, Player, Never };

class Sides {
public:
    explicit Sides(const Index& i) : i_(i) {
        for (const auto& [id, n] : i.nodes) {
            if (is_server_test(*n)) {
                tests_[id] = i.yes_no(id);
            } else if (n->type == kBranchType) {
                const DataLink* l = i.wire(id, "condition");
                if (l == nullptr) continue;
                const auto [yes, no] = means(l->from, l->out_port, 0);
                const auto [yes_exit, no_exit] = i.yes_no(id);
                std::pair<int, int> test{-1, -1};
                for (const auto& [says, exit] : {std::pair{yes, yes_exit}, std::pair{no, no_exit}}) {
                    if (says == Says::Server) test.first = exit;
                    if (says == Says::Player) test.second = exit;
                }
                if (test != std::pair{-1, -1}) tests_[id] = test;
            }
        }
        const std::unordered_set<u32> player = walk(true), server = walk(false);
        find_unasked();
        for (const u32 id : player) side_[id] = server.contains(id) ? Side::Both : Side::Player;
        for (const u32 id : server) side_.try_emplace(id, Side::Server);
        // values are where the steps that use them are
        std::deque<u32> todo;
        for (const auto& [id, side] : side_) todo.push_back(id);
        const std::unordered_map<u32, Side> steps = side_;
        while (!todo.empty()) {
            const u32 id = todo.front();
            todo.pop_front();
            for (const DataLink* l : Index::rows(i.data, id)) {
                if (steps.contains(l->from)) continue;
                Side&      side = side_[l->from];
                const Side with = side == Side::None || side == side_[id] ? side_[id] : Side::Both;
                if (with == side) continue;
                side = with;
                todo.push_back(l->from);
            }
        }
    }

    Side of(u32 id) const {
        const auto it = side_.find(id);
        return it == side_.end() ? Side::None : it->second;
    }
    bool is_test(u32 id) const { return tests_.contains(id); }
    // Some way in passes neither "am I the server" nor "is it the local player", so several games run it.
    bool is_unasked(u32 id) const { return unasked_.contains(id); }

private:
    // A function begins where this script calls it; one it doesn't call may be called by any script.
    void find_unasked() {
        std::vector<u32> todo;
        for (const auto& [id, n] : i_.nodes) {
            if (!i_.before.contains(id) && !i_.callers.contains(id)) todo.push_back(id);
        }
        while (!todo.empty()) {
            const u32 id = todo.back();
            todo.pop_back();
            if (!unasked_.insert(id).second) continue;
            const auto test = tests_.find(id);
            const int  asked = test != tests_.end() ? test->second.first : i_.node(id).type == "R15NetLocalPlayerNode" ? kLocalExit : -2;
            for (const Link& l : Index::rows(i_.outs, id)) {
                if (l.exit < 0 || l.exit != asked) todo.push_back(l.to);
            }
            if (i_.role(id) != NodeRole::CallFunction) continue;
            if (const GraphFunction* f = i_.called(i_.node(id)); f != nullptr && i_.nodes.contains(f->entry)) todo.push_back(f->entry);
        }
    }

    std::unordered_set<u32> walk(bool as_player) const {
        std::vector<u32> todo;
        for (const auto& [id, n] : i_.nodes) {
            if (!i_.before.contains(id) && (i_.outs.contains(id) || is_entry(i_.role(id)))) todo.push_back(id);
        }
        std::unordered_set<u32> seen;
        while (!todo.empty()) {
            const u32 id = todo.back();
            todo.pop_back();
            if (!seen.insert(id).second) continue;
            const auto test = tests_.find(id);
            const int  closed = test == tests_.end() ? -2 : as_player ? test->second.first : test->second.second;
            for (const Link& l : Index::rows(i_.outs, id)) {
                if (l.exit < 0 || l.exit != closed) todo.push_back(l.to);
            }
        }
        return seen;
    }

    std::pair<Says, Says> means(u32 id, std::string_view port, int depth) const {
        const std::pair   nothing{Says::Nothing, Says::Nothing};
        const std::string& t = i_.node(id).type;
        if (depth > 8) return nothing;
        if (asks_for_server(*i_.step(id).info, port)) return {Says::Server, Says::Player};
        const auto one = [&](const char* p) -> std::pair<Says, Says> {
            if (const DataLink* l = i_.wire(id, p)) return means(l->from, l->out_port, depth + 1);
            const Literal* l = i_.literal(id, p);
            if (l == nullptr || i_.read(id, p) != nullptr) return nothing;
            return l->bits != 0 ? std::pair{Says::Nothing, Says::Never} : std::pair{Says::Never, Says::Nothing};
        };
        // what follows when both hold, and when at least one does
        const auto both = [](Says x, Says y) { return y == Says::Nothing || y == Says::Never ? (x != Says::Nothing ? x : y) : x == Says::Nothing || x == Says::Never ? y : x; };
        const auto either = [](Says x, Says y) { return x == Says::Never ? y : y == Says::Never || x == y ? x : Says::Nothing; };
        if (t == "Not") {
            const auto [yes, no] = one("value");
            return {no, yes};
        }
        if (t == "BoolToInteger") return one("value");
        if (t == "EqualInteger" || t == "NotEqualInteger") {
            const bool     left = i_.wire(id, "a") != nullptr;
            const Literal* k = i_.literal(id, left ? "b" : "a");
            if (k == nullptr || k->bits > 1 || i_.fed(id, left ? "b" : "a")) return nothing;
            const auto [yes, no] = one(left ? "a" : "b");
            return (k->bits == 1) == (t == "EqualInteger") ? std::pair{yes, no} : std::pair{no, yes};
        }
        if (t == "And" || t == "Or") {
            const auto [a, not_a] = one("a");
            const auto [b, not_b] = one("b");
            return t == "And" ? std::pair{both(a, b), either(not_a, not_b)} : std::pair{either(a, b), both(not_a, not_b)};
        }
        return nothing;
    }

    const Index&                                 i_;
    std::unordered_map<u32, std::pair<int, int>> tests_;   // node -> the exit only the server takes, only a player's game takes; -1: none
    std::unordered_map<u32, Side>                side_;
    std::unordered_set<u32>                      unasked_;
};

std::set<u64> events_of(const Index& i, u32 id) {
    std::set<u64> out;
    for (const auto& [port, l] : i.node(id).literals) {
        if ((port == "event" || port == "name" || port.starts_with("event.")) && l.bits != 0) out.insert(l.bits);
    }
    return out;
}

// The server half of one graph: a step stays unless it is certain that the server has nothing to do with it.
class Half {
public:
    Half(const Index& i, const Sides& sides, const ServerContext& m, u64 script) : i_(i), sides_(sides), m_(m), script_(script) {
        for (const auto& [id, n] : i.nodes) {
            const Side side = sides.of(id);
            if (i.before.contains(id) && side != Side::None && side != Side::Player && stays(id)) sinks_.insert(id);
        }
        for (const GraphFunction& f : i.g.functions) {
            if (!m.results.contains(function_hash(f)) && std::ranges::none_of(f.aliases, [&](u64 a) { return m.results.contains(a); })) continue;
            for (const u32 id : i.reach({f.entry})) {
                if (i.role(id) == NodeRole::SetParam && sides.of(id) != Side::Player) sinks_.insert(id);
            }
        }
        slice();
        if (m.whole) {
            for (const auto& [id, n] : i.nodes) keep_.insert(id);
        }
    }

    bool keeps(u32 id) const { return keep_.contains(id); }
    bool is_sink(u32 id) const { return m_.whole || sinks_.contains(id); }
    const std::set<u32>&              kept() const { return keep_; }
    const std::map<u32, std::string>& told() const { return told_; }
    bool                              is_unasked(u32 id) const { return sides_.is_unasked(id); }
    std::span<const ScriptState>      states() const {
        const auto it = m_.states.find(script_);
        return it == m_.states.end() ? std::span<const ScriptState>{} : it->second;
    }

    // Adds what this half waits for, reads and asks: whoever does that must have it in his half.
    void teach(ServerContext& m) const {
        for (const u32 id : keep_) {
            const StepType& t = i_.step(id);
            const NodeRole  role = t.info->role;
            const auto&     name = i_.node(id).type;
            if (role == NodeRole::OnEvent || role == NodeRole::WaitEvent) {
                const std::set<u64> events = events_of(i_, id);
                m.events.insert(events.begin(), events.end());
                if (role == NodeRole::WaitEvent && i_.fed(id, "event")) m.every_event = true;
            } else if (name.starts_with("ExternalScript")) {
                const auto x = i_.number(id, {"variablename", "name"});
                if (!x) m.every_variable = true;
                else if (*x != 0) m.asked.insert(*x);
            } else if (role == NodeRole::CallExternal && is_sink(id)) {
                const auto& reads = Index::rows(i_.reads, id);
                const auto  x = i_.number(id, {"function"});
                if (x && std::ranges::any_of(reads, [](const VariableRead* r) { return parse_external_out_port(r->port).has_value(); })) m.results.insert(*x);
            } else if (t.reads_kept) {
                if (name.find("Blackboard") != std::string::npos) m.blackboard = true;
                else m.lists.insert(script_);
            }
            const auto own = [&](const std::string& variable) {
                if (const auto v = i_.variables.find(variable); v != i_.variables.end()) m.own.insert(variable_key(*v->second));
            };
            for (const VariableRead* r : Index::rows(i_.reads, id)) own(r->variable);
            if (role == NodeRole::GetVariable) own(i_.node(id).variable);
            if ((t.group == Group::Objects || t.group == Group::Physics) && !is_flow(id)) {
                const Object x = object_of(id);
                if (x.own) m.watched_own.insert(script_);
                else if (x.id) m.watched.insert(*x.id);
            }
        }
        for (const GraphFunction& f : i_.g.functions) {
            if (!keep_.contains(f.entry)) continue;
            m.functions.insert(function_hash(f));
            m.functions.insert(f.aliases.begin(), f.aliases.end());
        }
    }

    struct Object {
        bool               own{};
        std::optional<u64> id;   // neither: worked out while the script runs
    };
    Object object_of(u32 id) const {
        const auto x = i_.number(id, {kObjectPorts[0], kObjectPorts[1], kObjectPorts[2], kObjectPorts[3], kObjectPorts[4]});
        if (x && (*x == 0 || *x == kNobody)) return {true, std::nullopt};
        return {false, x};
    }

private:
    bool is_flow(u32 id) const { return i_.before.contains(id) || is_entry(i_.role(id)); }

    bool for_local_player(u32 id) const {
        for (const auto& [port, l] : i_.node(id).literals) {
            if (l.bits == kLocalPlayer && !port.ends_with("fparam")) return true;
        }
        return std::ranges::any_of(Index::rows(i_.data, id), [&](const DataLink* l) {
            return i_.node(l->from).type.find("LocalPlayer") != std::string::npos && std::ranges::find(kObjectPorts, l->in_port) != std::end(kObjectPorts);
        });
    }

    bool tell(u32 id, const char* why) {
        told_.try_emplace(id, why);
        return true;
    }

    bool by_name(u32 id, std::initializer_list<const char*> ports, bool every, bool known_only_here, const auto& known, const char* why) {
        const auto x = i_.number(id, ports);
        if (!x) return tell(id, why);
        return every || known_only_here || known(*x);
    }

    bool stays(u32 id) {
        const GraphNode& n = i_.node(id);
        const StepType&  t = i_.step(id);
        const NodeRole   role = t.info->role;
        const bool       only_server = sides_.of(id) == Side::Server;
        if (t.group == Group::Role || takes_time(n, role)) return false;
        if (role == NodeRole::SetVariable) {
            const auto v = i_.variables.find(n.variable);
            return m_.every_variable || (v != i_.variables.end() && m_.asked.contains(variable_key(*v->second)));
        }
        if (role == NodeRole::SetVariableByName) return m_.every_variable;
        if (n.type.starts_with("SetExternalScript")) {
            return by_name(id, {"name", "variablename"}, m_.every_variable, only_server, [&](u64 x) { return m_.asked.contains(x) || m_.own.contains(x); },
                           "The variable's name is worked out while the script runs, so the server always writes it.");
        }
        if (role == NodeRole::CallExternal) {
            return by_name(id, {"function"}, m_.every_function, only_server, [&](u64 x) { return m_.functions.contains(x); },
                           "The function's name is worked out while the script runs, so the server always calls it.");
        }
        if (is_send(n)) {
            if (i_.fed(id, "event") || i_.fed(id, "name")) return tell(id, "The event's name is worked out while the script runs, so the server always sends it.");
            return m_.every_event || only_server || std::ranges::any_of(events_of(i_, id), [&](u64 e) { return m_.events.contains(e); });
        }
        if (n.raw) {
            const Group g = i_.step_types.group_of_class(n.raw->node.type_class);
            return g != Group::Show && g != Group::Own;
        }
        if (role == NodeRole::CustomStep) return true;
        if (t.group == Group::Flow || t.group == Group::Show) return false;
        if (t.keeps) return only_server || (n.type.find("Blackboard") != std::string::npos ? m_.blackboard : m_.lists.contains(script_));
        if (t.group == Group::Missed) {
            tell(id, "This changes how things move in a match, but a game server can't do it yet, so it is left out there.");
            return false;
        }
        if (t.group == Group::Own || (!n.type.starts_with("R15Net") && for_local_player(id))) {
            if (only_server) tell(id, "This stands behind \"am I the server\", but a server has no player of its own: it never happens.");
            return false;
        }
        if (t.group == Group::Objects) {
            const Object x = object_of(id);
            if (only_server || (x.own ? m_.watched_own.contains(script_) : x.id && m_.watched.contains(*x.id))) return true;
            if (!x.own && !x.id) return tell(id, "Which object this is about is worked out while the script runs, so the server does it too.");
            if (!m_.objects) return tell(id, "It isn't known whether this object is a zone, networked or solid, so the server does it too.");
            const ServerObjects& o = *m_.objects;
            return x.own ? o.scripts.contains(script_) : o.zones.contains(*x.id) || o.networked.contains(*x.id) || o.solid.contains(*x.id);
        }
        if (t.group == Group::Unknown)
            return tell(id, "This kind of step isn't one of those a server is known to need, so the server is asked for it.");
        return true;
    }

    void slice() {
        std::unordered_map<std::string, std::vector<u32>> writers;
        std::vector<u32>                                  outputs;
        for (const auto& [id, n] : i_.nodes) {
            const NodeRole role = i_.role(id);
            if (role == NodeRole::SetParam) outputs.push_back(id);
            if (role == NodeRole::SetVariable) writers[n->variable].push_back(id);
            if (role != NodeRole::SetVariableByName) continue;
            for (const GraphVariable& v : i_.g.variables) {
                if (v.kind == VarKind::Flag) writers[v.name].push_back(id);
            }
        }
        for (const auto& [id, n] : i_.nodes) {
            if (i_.role(id) != NodeRole::CallExternal) continue;
            for (const VariableRead* r : Index::rows(i_.reads, id)) {
                if (parse_external_out_port(r->port)) writers[r->variable].push_back(id);
            }
        }
        std::vector<u32> todo(sinks_.begin(), sinks_.end());
        for (;;) {
            while (!todo.empty()) {
                const u32 id = todo.back();
                todo.pop_back();
                if (sides_.of(id) == Side::Player || !keep_.insert(id).second) continue;
                for (const DataLink* l : Index::rows(i_.data, id)) {
                    todo.push_back(l->from);
                    if (i_.role(l->from) == NodeRole::CallFunction) {
                        if (const GraphFunction* f = i_.called(i_.node(l->from))) {
                            for (const u32 in : i_.reach({f->entry})) {
                                if (i_.role(in) == NodeRole::SetParam) todo.push_back(in);
                            }
                        }
                    } else if (is_flow(l->from) && !sinks_.contains(l->from) && (i_.step(l->from).group == Group::Show || i_.step(l->from).group == Group::Own)) {
                        tell(id, "It uses a result of a step only a player's game has.");
                    }
                }
                const auto more = [&](const std::vector<u32>& ids) { todo.insert(todo.end(), ids.begin(), ids.end()); };
                more(Index::rows(i_.before, id));
                more(Index::rows(i_.callers, id));
                const auto written_by = [&](const std::string& variable) {
                    const auto w = writers.find(variable);
                    if (w == writers.end()) return;
                    more(w->second);
                    for (const u32 writer : w->second) {
                        if (i_.role(writer) == NodeRole::CallExternal && sides_.of(writer) != Side::Player) sinks_.insert(writer);
                    }
                };
                // a function can read back an output it has set before
                for (const auto& [port, l] : i_.node(id).literals) {
                    if (!port.ends_with("fparam") || port == "output.fparam") continue;
                    for (const std::size_t f : Index::rows(i_.within, id)) {
                        const ParamPlace* read = i_.place(f, l.bits);
                        for (const u32 writer : outputs) {
                            if (read != nullptr && read == i_.place(f, i_.setting(writer, "output.fparam")) && Index::rows(i_.within, writer).contains(f)) todo.push_back(writer);
                        }
                    }
                }
                for (const VariableRead* r : Index::rows(i_.reads, id)) written_by(r->variable);
                if (i_.role(id) == NodeRole::GetVariable) written_by(i_.node(id).variable);
            }
            todo = waits_behind();
            if (todo.empty()) return;
        }
    }

    // A loop, a call or a timeline lasts as long as the waits in it, and an event starts its steps again only when its
    // threads have ended. So those waits stay even when everything beside them only shows something.
    std::vector<u32> waits_behind() const {
        std::vector<u32> from, out;
        for (const u32 id : keep_) {
            const NodeRole role = i_.role(id);
            const bool     loop = role == NodeRole::While || role == NodeRole::ForLoop || role == NodeRole::Repeat;
            for (const Link& l : Index::rows(i_.outs, id)) {
                if (role == NodeRole::OnEvent || l.exit < 0 || (loop && l.exit == 0)) from.push_back(l.to);
            }
            if (role == NodeRole::CallFunction) {
                if (const GraphFunction* f = i_.called(i_.node(id))) from.push_back(f->entry);
            }
        }
        // a change of state lasts as long as the functions of both states
        for (const ScriptState& s : states()) {
            for (const char* moment : kStateMoments) {
                if (const GraphFunction* f = state_function(i_.g, s, moment); f != nullptr && !keep_.empty()) from.push_back(f->entry);
            }
        }
        for (const u32 id : i_.reach(from)) {
            if (!keep_.contains(id) && sides_.of(id) != Side::Player && (takes_time(i_.node(id), i_.role(id)))) out.push_back(id);
        }
        return out;
    }

    const Index&               i_;
    const Sides&               sides_;
    const ServerContext&       m_;
    u64                        script_;
    std::set<u32>              sinks_, keep_;
    std::map<u32, std::string> told_;
};

std::string json_text(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(c));
            out += b;
        } else {
            out += c;
        }
    }
    return out + '"';
}

bool is_utf8(std::string_view s) {
    for (std::size_t k = 0; k < s.size();) {
        const auto c = static_cast<unsigned char>(s[k]);
        const std::size_t more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 9;
        if (k + more >= s.size()) return false;
        for (std::size_t j = 1; j <= more; ++j) {
            if ((static_cast<unsigned char>(s[k + j]) & 0xC0) != 0x80) return false;
        }
        k += more + 1;
    }
    return true;
}

std::string number_text(float v) {
    char b[32];
    return std::string(b, std::to_chars(b, b + sizeof b, v).ptr);
}
std::string symbol_input(u64 v) { return "{\"s\":\"" + hex16(v) + "\"}"; }
constexpr const char *kTrue = "{\"b\":true}", *kFalse = "{\"b\":false}";
std::string int_input(i64 v) { return "{\"i\":" + std::to_string(static_cast<std::int32_t>(static_cast<u32>(v))) + "}"; }

const char* type_name(VarKind k) {
    switch (k) {
        case VarKind::Int: return "int";
        case VarKind::Real: return "real";
        case VarKind::Flag:
        case VarKind::Bool: return "flag";
        case VarKind::Symbol:
        case VarKind::SoundSymbol: return "symbol";
        case VarKind::Actor: return "actor";
        case VarKind::String: return "string";
        case VarKind::Real2: return "real2";
        case VarKind::Real3: return "real3";
        case VarKind::Real4: return "real4";
        case VarKind::Rotation: return "rotation";
        case VarKind::AssetElement: return nullptr;
    }
    return nullptr;
}

// The interpreter's operators for the steps a helper's row is written in.
struct StepOperator {
    const char*              name;
    std::vector<const char*> inputs;
};
const std::unordered_map<std::string_view, StepOperator>& step_operators() {
    static const std::vector<const char*>                              ab = {"a", "b"}, value = {"value"};
    static const std::unordered_map<std::string_view, StepOperator> table = {
        {"fadd", {"AddNumbers", ab}}, {"fsub", {"SubtractNumbers", ab}}, {"fmul", {"MultiplyNumbers", ab}}, {"fdiv", {"DivideNumbers", ab}},
        {"fdivz", {"SafeDivideNumbers", ab}}, {"fround", {"RoundNumber", ab}}, {"fpowi", {"PowerNumber", ab}}, {"flerp", {"LerpNumber", {"start", "end", "blend"}}},
        {"fmin", {"MinNumber", ab}}, {"fmax", {"MaxNumber", ab}}, {"fabs", {"AbsNumber", value}}, {"fneg", {"NegateNumber", value}},
        {"fsin", {"SineNumber", value}}, {"finvsqrt", {"InverseSqrtNumber", value}}, {"facos", {"AcosExpression", value}},
        {"iadd", {"AddIntegers", ab}}, {"isub", {"SubtractIntegers", ab}}, {"imul", {"MultiplyIntegers", ab}}, {"idiv", {"DivideIntegers", ab}},
        {"irem", {"RemainderIntegers", ab}}, {"iand", {"BitwiseAndIntegers", ab}}, {"ior", {"BitwiseOrIntegers", ab}}, {"ixor", {"BitwiseXorIntegers", ab}},
        {"ishl", {"ShiftLeftInteger", ab}}, {"isar", {"ShiftRightInteger", ab}}, {"ishr", {"ShiftRightUnsignedInteger", ab}}, {"imulhi", {"MultiplyHighInteger", ab}},
        {"fgt", {"GreaterNumber", ab}}, {"fge", {"GreaterOrEqualNumber", ab}}, {"fne", {"NotEqualNumber", ab}}, {"funo", {"EitherNotANumber", ab}},
        {"fue", {"EqualOrNotANumber", ab}}, {"igt", {"GreaterInteger", ab}}, {"ige", {"GreaterOrEqualInteger", ab}}, {"ilt", {"LessInteger", ab}},
        {"ile", {"LessOrEqualInteger", ab}}, {"ieq", {"EqualInteger", ab}}, {"ine", {"NotEqualInteger", ab}}, {"iugt", {"GreaterUnsignedInteger", ab}},
        {"iuge", {"GreaterOrEqualUnsignedInteger", ab}}, {"iult", {"LessUnsignedInteger", ab}}, {"iule", {"LessOrEqualUnsignedInteger", ab}},
        {"not", {"Not", value}}, {"sel", {"SelectNumber", {"condition", "if true", "if false"}}}, {"scat", {"ConcatenateText", ab}},
        {"ssub", {"PartOfText", {"text", "start", "length"}}}, {"scmp", {"CompareText", ab}}, {"sicmp", {"CompareTextIgnoreCase", ab}}, {"slen", {"TextLength", value}},
        {"supper", {"UppercaseText", value}}, {"s0", {"TextFirstCharacter", value}}, {"qieq", {"EqualSymbol", ab}}, {"qine", {"NotEqualSymbol", ab}},
        {"i2f", {"IntegerToNumber", value}}, {"u2f", {"UnsignedIntegerToNumber", value}}, {"f2i", {"NumberToInteger", value}}, {"b2i", {"BoolToInteger", value}},
        {"aq0", {"ActorGamespace", value}}, {"aw8", {"ActorIndex", value}}, {"aw10", {"ActorIndexHigh", value}}, {"aw12", {"ActorGeneration", value}},
        {"aq16", {"ActorId", value}},
    };
    return table;
}

// Engine questions the interpreter answers itself, with the inputs it takes.
const std::vector<std::string_view>* known_question(std::string_view type) {
    static const std::unordered_map<std::string_view, std::vector<std::string_view>> table = {
        {"inttostring", {"value_in", "numleadingzeros"}}, {"realtostring", {"value_in", "precision", "minimumcharacters"}},
        {"stringtosymbol", {"value_in"}}, {"inttosymbol", {"value_in"}}, {"actortosymbol", {"value_in"}},
    };
    const auto it = table.find(type);
    return it == table.end() ? nullptr : &it->second;
}

const char* choice_operator(std::string_view type) {
    return type == "SelectIntExpression"      ? "SelectInteger"
           : type == "SelectRealExpression"   ? "SelectNumber"
           : type == "SelectSymbolExpression" ? "SelectSymbol"
           : type == "SelectStringExpression" ? "SelectText"
                                              : nullptr;
}

bool runs_itself(std::string_view step) {
    static const std::unordered_set<std::string_view> names = {
        "Branch", "SetVariable", "DelayNode", "RandomDelayNode", "WaitAFrameNode", "WaitUntil", "WaitForEvent", "While", "ForLoop", "Repeat", "Fork", "Join", "Toggle",
        "Random", "Shuffle", "Switch", "CallFunction", "CallExternalFunction", "SendEvent", "SendEventNode", "SendEventGlobalNode"};
    return names.contains(step) || step.starts_with("SetFunctionOutput") || step.starts_with("SetExternalScript");
}

std::string base_port(std::string_view port) { return std::string(port.ends_with(".fparam") ? port.substr(0, port.size() - 7) : port); }

bool is_mark(std::string_view port) {
    for (const std::string_view mark : {".accessor", ".separate", ".nodeid", ".flag", ".nodefparam", ".vector"}) {
        if (port.ends_with(mark)) return true;
    }
    return false;
}

class Writer {
public:
    Writer(const Index& i, const Half& half, const ServerContext& m) : i_(i), half_(half), m_(m) {}

    ServerProgram write() {
        for (const auto& [id, why] : half_.told()) {
            if (half_.keeps(id) || i_.step(id).group == Group::Missed) note(id, why);
        }
        for (const GraphVariable& v : i_.g.variables) {
            if (v.kind != VarKind::AssetElement && m_.asked.contains(variable_key(v))) variable(i_.nodes.begin()->first, v.name);
        }
        write_starts();
        for (std::size_t k = 0; k < i_.g.functions.size(); ++k) {
            const GraphFunction& f = i_.g.functions[k];
            if (f.concurrency != 0 && half_.keeps(f.entry) && i_.nodes.contains(f.entry)) function_row(k);
        }
        while (!todo_.empty()) {
            const auto [id, at] = todo_.front();
            todo_.pop_front();
            write_step(id, at);
        }
        write_functions();
        tidy();
        if (steps_.size() > kMostSteps || values_.size() > kMostValues) gap(i_.nodes.begin()->first, "This script is larger than a server takes.");

        ServerProgram out;
        for (const auto& [id, why] : gaps_) out.gaps.push_back({lowered_id(i_.node(id)), why});
        for (const auto& [id, why] : notes_) out.notes.push_back({lowered_id(i_.node(id)), why});
        for (const auto& [id, n] : i_.nodes) {
            const u32 use = n->type.starts_with("PlayAnimation") ? kAnimatesObject : wall_use(id);
            use_walls(id, use == 0 || use == kAnimatesObject || half_.keeps(id) ? use : kPlayersOnly);
        }
        out.walls = std::move(walls_);
        out.held = std::move(held_);
        if (!gaps_.empty() || (steps_.empty() && variables_.empty())) return out;
        out.needs = needs();
        out.switched = std::move(switched_);
        out.switches_own = switches_own_;
        out.switches_any = switches_any_;
        out.shared.assign(shared_.begin(), shared_.end());
        out.locals.assign(locals_.begin(), locals_.end());
        out.asked_parts.assign(asked_parts_.begin(), asked_parts_.end());
        for (const auto& [id, n] : i_.nodes)
            if (half_.keeps(id)) ask_values(id, "*");
        out.asked_values.assign(asked_values_.begin(), asked_values_.end());
        out.json = "{\"program\":1,\"name\":" + json_text(name_) + ",\"threads\":" + std::to_string(threads()) + ",\"vars\":[" + joined(variables_) + "],\"starts\":[" +
                   joined_rows(starts_) + "]," + (run_.empty() ? "" : "\"run\":[" + joined_rows(run_) + "],") + "\"functions\":[" + joined_rows(function_rows_) + "]," + states_json() + "\"steps\":[";
        for (std::size_t k = 0; k < steps_.size(); ++k) out.json += (k ? "," : "") + step_json(steps_[k]);
        out.json += "],\"values\":[" + joined(values_) + "],\"needs\":[";
        for (std::size_t k = 0; k < out.needs.size(); ++k) out.json += (k ? "," : "") + json_text(out.needs[k]);
        out.json += "]}";
        return out;
    }

    void set_name(std::string name) { name_ = std::move(name); }

private:
    std::string states_json() const {
        std::string out;
        for (const ScriptState& s : half_.states()) {
            out += (out.empty() ? "\"states\":[{\"stack\":\"" : ",{\"stack\":\"") + hex16(s.stack) + "\",\"name\":\"" + hex16(s.name) + "\"";
            for (const char* moment : kStateMoments) {
                const GraphFunction* f = state_function(i_.g, s, moment);
                const auto           row = f != nullptr ? functions_at_.find(static_cast<std::size_t>(f - i_.g.functions.data())) : functions_at_.end();
                if (row != functions_at_.end()) out += ",\"" + std::string(moment) + "\":" + std::to_string(row->second);
            }
            out += "}";
        }
        return out.empty() ? out : out + "],";
    }

    using Inputs = std::vector<std::pair<std::string, std::string>>;
    struct Step {
        std::string      id, what;
        Inputs           in;
        std::vector<int> next;
        std::string      more;   // var, fn, param or cases, with a comma before it
        bool             every_exit{};   // the number of exits means something: -1 at the end stays
    };

    // A start or a function: its JSON around the number of its first step.
    struct Row {
        std::string before;
        int         step{};
        std::string after;
        u64         event{};
        bool        drops{};   // an empty one goes: whether it hears its event is worked out while the script runs
    };

    static std::string joined_rows(const std::vector<Row>& rows) {
        std::string out;
        for (std::size_t k = 0; k < rows.size(); ++k) out += (k ? "," : "") + rows[k].before + std::to_string(rows[k].step) + rows[k].after;
        return out;
    }
    static std::string joined(const std::vector<std::string>& rows) {
        std::string out;
        for (std::size_t k = 0; k < rows.size(); ++k) out += (k ? "," : "") + rows[k];
        return out;
    }
    static std::string object(const Inputs& in) {
        std::string out = "{";
        for (std::size_t k = 0; k < in.size(); ++k) out += (k ? "," : "") + json_text(in[k].first) + ":" + in[k].second;
        return out + "}";
    }
    static std::string step_json(const Step& s) {
        std::string out = "{\"id\":" + json_text(s.id) + ",\"do\":" + json_text(s.what) + s.more;
        if (!s.in.empty()) out += ",\"in\":" + object(s.in);
        std::size_t n = s.next.size();
        while (!s.every_exit && n > 0 && s.next[n - 1] < 0) --n;
        if (n > 0) {
            out += ",\"next\":[";
            for (std::size_t k = 0; k < n; ++k) out += (k ? "," : "") + std::to_string(s.next[k]);
            out += "]";
        }
        return out + "}";
    }

    // Where a step that does nothing itself leads; nullopt: it does something.
    static std::optional<int> passes_to(const Step& s) {
        const auto exit = [&](std::size_t k) { return k < s.next.size() ? s.next[k] : -1; };
        if (s.what == "Branch") {
            const std::string test = s.in.empty() ? kFalse : s.in.front().second;
            if (test == kTrue) return exit(0);
            if (test == kFalse || exit(0) == exit(1)) return exit(1);
        }
        if (s.what == "ForLoop" && exit(0) < 0) return exit(1);
        if (s.what == "Fork" && exit(1) < 0) return exit(0);
        if (s.what == "Switch" && std::ranges::all_of(s.next, [](int to) { return to < 0; })) return -1;
        return std::nullopt;
    }

    // Calls `use` with every value number in a piece of JSON; what it returns takes the number's place.
    template <class Use>
    static void each_value(std::string& json, Use&& use) {
        const auto numbers = [&](std::string_view mark) {
            for (std::size_t at = json.find(mark); at != std::string::npos; at = json.find(mark, at + 1)) {
                const std::size_t from = at + mark.size(), to = json.find_first_not_of("0123456789", from);
                json.replace(from, to - from, std::to_string(use(std::atoi(json.c_str() + from))));
            }
        };
        numbers("{\"x\":");
        if (json.starts_with("[\"lane\",")) numbers("[\"lane\",");
    }

    // A start takes a thread even if nothing of it is left, so that the threads after it have the numbers they have in the
    // players' games: they run in that order. It ends at once. An event only gets one if a start with steps hears it too.
    void keep_empty_starts() {
        std::set<u64> heard;
        for (const Row& r : starts_) {
            if (r.step >= 0) heard.insert(r.event);
        }
        if (std::ranges::all_of(run_, [](const Row& r) { return r.step < 0; })) run_.clear();
        const bool runs = !heard.empty() || !run_.empty() || !function_rows_.empty();
        std::erase_if(starts_, [&](const Row& r) { return r.step < 0 && (r.drops || (r.event == 0 ? !runs : !heard.contains(r.event))); });
        int nothing = -1;
        for (auto* rows : {&starts_, &run_}) {
            for (Row& r : *rows) {
                if (r.step >= 0) continue;
                if (nothing < 0) nothing = add_step("nothing", "Branch");
                r.step = nothing;
            }
        }
    }

    // Takes out what has no effect: tests whose exits lead to the same place, steps nothing reaches, values nothing uses.
    void tidy() {
        const auto settle = [&](int to) {
            for (std::size_t hops = 0; to >= 0 && hops <= steps_.size(); ++hops) {
                const auto on = passes_to(steps_[static_cast<std::size_t>(to)]);
                if (!on) return to;
                to = *on;
            }
            return to;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (Step& s : steps_) {
                for (int& to : s.next) {
                    const int on = settle(to);
                    changed |= on != to;
                    to = on;
                }
            }
        }
        for (auto* rows : {&starts_, &run_, &function_rows_}) {
            for (Row& r : *rows) r.step = settle(r.step);
        }
        keep_empty_starts();
        std::vector<int> step_at(steps_.size(), -1), todo;
        const auto       reach = [&](int to) {
            if (to < 0 || step_at[static_cast<std::size_t>(to)] >= 0) return;
            step_at[static_cast<std::size_t>(to)] = 0;
            todo.push_back(to);
        };
        for (auto* rows : {&starts_, &run_, &function_rows_}) {
            for (const Row& r : *rows) reach(r.step);
        }
        while (!todo.empty()) {
            const int at = todo.back();
            todo.pop_back();
            for (const int to : steps_[static_cast<std::size_t>(at)].next) reach(to);
        }
        std::vector<Step>               kept;
        std::unordered_set<std::string> ids;
        for (std::size_t k = 0; k < steps_.size(); ++k) {
            if (step_at[k] < 0) continue;
            step_at[k] = static_cast<int>(kept.size());
            ids.insert(steps_[k].id);
            kept.push_back(std::move(steps_[k]));
        }
        steps_ = std::move(kept);
        const auto renumber = [&](int& to) { to = to < 0 ? -1 : step_at[static_cast<std::size_t>(to)]; };
        for (Step& s : steps_) std::ranges::for_each(s.next, renumber);
        for (auto* rows : {&starts_, &run_, &function_rows_}) {
            for (Row& r : *rows) renumber(r.step);
        }
        for (const auto& [value, call] : results_) {
            if (!ids.contains(node_name(call))) values_[static_cast<std::size_t>(value)] = "[\"op\",\"AddIntegers\",{}]";   // its call never runs: zero
        }

        std::vector<bool> used(values_.size());
        const auto        mark = [&](int k) { return used[static_cast<std::size_t>(k)] = true, k; };
        for (Step& s : steps_) {
            for (auto& [port, x] : s.in) each_value(x, mark);
        }
        for (Row& r : starts_) each_value(r.after, mark);
        for (std::size_t k = values_.size(); k-- > 0;) {
            if (used[k]) each_value(values_[k], mark);
        }
        std::vector<int>         value_at(values_.size());
        std::vector<std::string> values;
        const auto               moved = [&](int k) { return value_at[static_cast<std::size_t>(k)]; };
        for (std::size_t k = 0; k < values_.size(); ++k) {
            if (!used[k]) continue;
            each_value(values_[k], moved);
            value_at[k] = static_cast<int>(values.size());
            values.push_back(std::move(values_[k]));
        }
        values_ = std::move(values);
        for (Step& s : steps_) {
            for (auto& [port, x] : s.in) each_value(x, moved);
        }
        for (Row& r : starts_) each_value(r.after, moved);
    }

    std::vector<std::string> needs() const {
        std::set<std::string> out;
        for (const Step& s : steps_) {
            if (!runs_itself(s.what)) out.insert(s.what);
        }
        constexpr std::string_view ask = "[\"ask\",\"";
        for (const std::string& v : values_) {
            if (!v.starts_with(ask)) continue;
            const std::string type = v.substr(ask.size(), v.find('"', ask.size()) - ask.size());
            if (!type.starts_with("ExternalScript") && type != "EventActivatingActorNodeIDExpression") out.insert(type);
        }
        return {out.begin(), out.end()};
    }

    void gap(u32 id, std::string why) { gaps_.try_emplace(id, std::move(why)); }
    void note(u32 id, std::string why) { notes_.try_emplace(id, std::move(why)); }

    // ---- variables

    int variable_row(const std::string& name, u64 hash, const char* type, const std::string& start) {
        const auto [at, fresh] = variables_at_.try_emplace(name, static_cast<int>(variables_.size()));
        if (fresh) variables_.push_back("{\"name\":" + json_text(name) + ",\"hash\":\"" + hex16(hash) + "\",\"type\":\"" + type + "\"" + start + "}");
        return at->second;
    }

    int variable(u32 id, const std::string& name, std::string_view part = {}) {
        const auto it = i_.variables.find(name);
        if (it == i_.variables.end()) {
            gap(id, "It uses a variable the script doesn't have.");
            return 0;
        }
        const GraphVariable& v = *it->second;
        if (v.kind == VarKind::AssetElement) return variable_row(name + "." + std::string(part), 0, "symbol", {});
        std::string start;
        if (v.initial_text) {
            start = ",\"start\":" + json_text(*v.initial_text);
            if (v.initial_text->size() > kMostText || !is_utf8(*v.initial_text)) gap(id, "The starting text of its variable has more than 63 bytes or isn't readable.");
        } else if (v.initial_vector) {
            start = ",\"starts\":[";
            for (std::size_t k = 0; k < v.initial_vector->size(); k += 8) {
                u64 word = 0;
                for (std::size_t j = k; j < std::min(k + 8, v.initial_vector->size()); ++j) word |= u64{(*v.initial_vector)[j]} << (8 * (j - k));
                start += (k ? ",\"" : "\"") + hex16(word) + "\"";
            }
            start += "]";
        } else if (v.kind == VarKind::Actor && !v.initial) {
            start = ",\"start\":\"" + hex16(variable_key(v)) + "\"";   // the game's "not set yet": no object has this number, and 0 is the script's own
        } else if (v.kind == VarKind::Symbol && !v.initial) {
            start = ",\"start\":\"" + hex16(kNobody) + "\"";
        } else if (v.initial && *v.initial != 0) {
            start = v.kind == VarKind::Real2 ? ",\"starts\":[\"" + hex16(*v.initial) + "\"]" : ",\"start\":\"" + hex16(*v.initial) + "\"";
        }
        return variable_row(name, variable_key(v), type_name(v.kind), start);
    }

    int helper_variable(const std::string& name, const char* type) { return variable_row(name, 0, type, {}); }

    // ---- values

    static std::optional<int> value_in(const std::string& input) {
        if (!input.starts_with("{\"x\":")) return std::nullopt;
        return std::atoi(input.c_str() + 5);
    }
    static std::string value_input(int k) { return "{\"x\":" + std::to_string(k) + "}"; }

    std::string push(u32 id, const std::string& key, std::string row, int depth = 0) {
        const auto [at, fresh] = values_at_.try_emplace(key, static_cast<int>(values_.size()));
        if (fresh) {
            values_.push_back(std::move(row));
            depths_.push_back(depth + 1);
            if (depth >= static_cast<int>(kDeepest)) gap(id, "More than 64 calculations hang on each other here; store a part of it in a variable first.");
        }
        return value_input(at->second);
    }
    int depth_of(const std::string& input) const {
        const auto k = value_in(input);
        return k ? depths_[static_cast<std::size_t>(*k)] : 0;
    }
    int depth_of(const Inputs& in) const {
        int d = 0;
        for (const auto& [port, input] : in) d = std::max(d, depth_of(input));
        return d;
    }
    // What a test or a choice gives when enough of its inputs are set values.
    static std::optional<std::string> known_result(std::string_view name, const Inputs& in) {
        const auto of = [&](std::string_view port) -> std::string {
            const auto x = std::ranges::find(in, port, &Inputs::value_type::first);
            return x == in.end() ? std::string() : x->second;
        };
        const auto is = [&](std::string_view port, bool what) {
            const std::string x = of(port);
            return what ? x == kTrue : x == kFalse || x.empty();
        };
        if (name == "Not") return is("value", true) ? std::optional<std::string>(kFalse) : is("value", false) ? std::optional<std::string>(kTrue) : std::nullopt;
        if (name == "And" || name == "Or") {
            const bool decides = name == "Or";
            if (is("a", decides) || is("b", decides)) return decides ? kTrue : kFalse;
            if (is("a", !decides)) return is("b", !decides) ? std::string(decides ? kFalse : kTrue) : of("b");
            if (is("b", !decides)) return of("a");
        }
        if (name == "BoolToInteger" && (is("value", true) || is("value", false))) return int_input(is("value", true));
        if (name == "EqualInteger" || name == "NotEqualInteger") {
            const auto a = of("a").empty() ? int_input(0) : of("a"), b = of("b").empty() ? int_input(0) : of("b");
            if (a.starts_with("{\"i\":") && b.starts_with("{\"i\":")) return (a == b) == (name == "EqualInteger") ? kTrue : kFalse;
        }
        return std::nullopt;
    }

    std::string operation(u32 id, const std::string& key, std::string_view name, const Inputs& in) {
        if (!m_.whole) {
            if (auto known = known_result(name, in)) return *known;
        }
        std::string row = "[\"op\"," + json_text(name) + "," + object(in) + "]";
        const bool  same_answer = name.find("Random") == std::string_view::npos;   // equal calculations are one
        return push(id, same_answer ? row : key, row, depth_of(in));
    }
    std::string lane(u32 id, const std::string& of, int k) {
        const auto x = value_in(of);
        if (!x) {
            gap(id, "It takes one number of a vector that isn't one.");
            return of;
        }
        return push(id, "lane:" + std::to_string(*x) + ":" + std::to_string(k), "[\"lane\"," + std::to_string(*x) + "," + std::to_string(k) + "]", depths_[*x]);
    }
    static int lane_number(std::string_view component) {
        const std::size_t k = component.size() == 1 ? std::string_view("xyzw").find(component) : std::string_view::npos;
        return k == std::string_view::npos ? -1 : static_cast<int>(k);
    }

    std::string variable_value(u32 id, const std::string& name, std::string_view part) {
        const auto it = i_.variables.find(name);
        const bool asset = it != i_.variables.end() && it->second->kind == VarKind::AssetElement;
        const int  v = variable(id, name, part);
        const std::string whole = push(id, "var:" + std::to_string(v), "[\"var\"," + std::to_string(v) + "]");
        const int         k = lane_number(part);
        return asset || k < 0 ? whole : lane(id, whole, k);
    }

    // The input or output of the enclosing function that byte `offset` of its parameters belongs to.
    std::optional<ParamPlace> param_at(u32 id, u64 offset) {
        std::optional<ParamPlace> found;
        for (const std::size_t f : Index::rows(i_.within, id)) {
            const ParamPlace* p = i_.place(f, offset);
            if (p == nullptr || (found && (found->index != p->index || found->kind != p->kind || found->from != p->from))) {
                gap(id, "It uses an input of the function around it that can't be told for certain; give each function its own copy of this step.");
                return std::nullopt;
            }
            found = *p;
        }
        if (!found) gap(id, "It uses an input of a function, but stands in none.");
        else if (found->index >= kMostParameters) gap(id, "It uses more than the first 12 inputs and outputs of its function.");
        return found;
    }

    std::string param_value(u32 id, u64 offset, bool one_number) {
        const auto p = param_at(id, offset);
        if (!p) return int_input(0);
        const std::string whole = push(id, "param:" + std::to_string(p->index), "[\"param\"," + std::to_string(p->index) + "]");
        return one_number && !vector_components(p->kind).empty() ? lane(id, whole, static_cast<int>((offset - p->from) / 4)) : whole;
    }

    std::string real_input(u32 id, u64 bits) {
        const float v = std::bit_cast<float>(static_cast<u32>(bits));
        if (std::isfinite(v)) return "{\"r\":" + number_text(v) + "}";
        const float over = std::isnan(v) ? 0.0f : v > 0 ? 1.0f : -1.0f;
        return operation(id, "real:" + hex16(bits), "DivideNumbers", {{"a", "{\"r\":" + number_text(over) + "}"}, {"b", "{\"r\":0}"}});
    }

    std::string literal_input(u32 id, const Literal& l) {
        switch (l.type) {
            case PinType::Int: return int_input(static_cast<i64>(l.bits));
            case PinType::Real: return real_input(id, l.bits);
            case PinType::Bool: return l.bits != 0 ? kTrue : kFalse;
            case PinType::Actor:
                if (l.bits == kMissingActor && !l.game_none) gap(id, "It names an object that is no longer in the level; pick another.");
                return "{\"a\":\"" + hex16(l.bits) + "\"}";
            case PinType::Text:
            case PinType::FixedText:
                if (l.text.size() > kMostText || !is_utf8(l.text)) gap(id, "Its text has more than 63 bytes or isn't readable; shorten it.");
                return "{\"t\":" + json_text(l.text) + "}";
            case PinType::Real2:
                return "{\"v\":[" + number_text(std::bit_cast<float>(static_cast<u32>(l.bits))) + "," + number_text(std::bit_cast<float>(static_cast<u32>(l.bits >> 32))) + "]}";
            default: return symbol_input(l.bits);
        }
    }

    // What feeds an input, in the order the export looks: a wire or variable, the function's own input, a set value.
    std::optional<std::string> input(u32 id, const std::string& port) {
        const GraphNode& n = i_.node(id);
        const bool       set_wins = text_port_wire_ignored(i_.g, i_.step_types.catalog(), n, port) && n.literals.contains(port);
        if (!set_wins) {
            if (const DataLink* l = i_.wire(id, port)) return value(l->from, l->out_port);
            if (const VariableRead* r = i_.read(id, port)) return variable_value(id, r->variable, r->component);
        }
        const std::size_t dot = port.rfind('.');
        const int         k = dot == std::string::npos ? -1 : lane_number(std::string_view(port).substr(dot + 1));
        if (const Literal* l = i_.literal(id, port + ".fparam")) return param_value(id, l->bits, k >= 0 || l->type == PinType::Real);
        if (const Literal* l = i_.literal(id, port)) return literal_input(id, *l);
        if (k >= 0 && i_.fed(id, port.substr(0, dot))) return lane(id, *input(id, port.substr(0, dot)), k);
        return std::nullopt;
    }

    std::vector<std::string> set_ports(u32 id) const {
        std::set<std::string> ports;
        for (const DataLink* l : Index::rows(i_.data, id)) ports.insert(l->in_port);
        for (const VariableRead* r : Index::rows(i_.reads, id)) ports.emplace(read_port(*r));
        for (const auto& [port, l] : i_.node(id).literals) {
            if (!is_mark(port)) ports.insert(base_port(port));
        }
        // The server asks for them in this order, as the players' games do.
        const std::vector<std::string> order = input_order(i_.g, i_.step_types.catalog(), id);
        const auto                     place = [&](const std::string& port) {
            const auto whole = std::ranges::find(order, port);
            return (whole != order.end() ? whole : std::ranges::find(order, port.substr(0, port.rfind('.')))) - order.begin();
        };
        std::vector<std::string> in_order(ports.begin(), ports.end());
        std::ranges::stable_sort(in_order, {}, place);
        return in_order;
    }

    Inputs inputs(u32 id) {
        Inputs out;
        for (const std::string& port : set_ports(id)) {
            const VariableRead* r = i_.read(id, port);
            const auto          v = r == nullptr ? i_.variables.end() : i_.variables.find(r->variable);
            if (v != i_.variables.end() && v->second->kind == VarKind::AssetElement && r->component.empty()) {
                for (const std::string_view part : kAssetElementParts) out.emplace_back(port + "." + std::string(part), variable_value(id, r->variable, part));
                continue;
            }
            if (auto in = input(id, port)) out.emplace_back(port, std::move(*in));
        }
        return out;
    }

    std::string value(u32 id, const std::string& port) {
        const GraphNode&    n = i_.node(id);
        const NodeTypeInfo& e = *i_.step(id).info;
        const std::string   key = node_name(id) + ":" + port;
        if (const auto it = values_at_.find(key); it != values_at_.end()) return value_input(it->second);
        if (!working_.insert(id).second) {
            gap(id, "This calculation needs its own result.");
            return int_input(0);
        }
        const std::string out = work_out(id, n, e, port, key);
        working_.erase(id);
        return out;
    }

    std::string work_out(u32 id, const GraphNode& n, const NodeTypeInfo& e, const std::string& port, const std::string& key) {
        if (n.raw) {
            gap(id, "The editor can't read this step, so it can't be given to a server.");
            return int_input(0);
        }
        if (e.role == NodeRole::GetVariable) {
            const std::size_t dot = port.find('.');
            return variable_value(id, n.variable, dot == std::string::npos ? std::string_view{} : std::string_view(port).substr(dot + 1));
        }
        if (e.role == NodeRole::CallFunction) return call_result(id, n, port);
        if (!m_.whole && asks_for_server(e, port)) return kTrue;
        if (!e.unsupported.empty()) {
            gap(id, e.unsupported);
            return int_input(0);
        }
        if (n.type == "EventSender") return push(id, "sender", "[\"ask\",\"EventActivatingActorNodeIDExpression\",\"nodeid\",{}]");
        if (e.role == NodeRole::Operator && e.module_class.empty() && e.helper_key == 0) {
            return operation(id, key, n.type, inputs(id));
        }
        if (!e.steps.empty() || !e.module_class.empty()) return helper(id, e, port);
        if (const char* select = choice_operator(n.type)) {
            if (auto x = choice(id, n, key, select)) return *x;
        }
        if (const auto* takes = known_question(n.type)) {
            Inputs in = inputs(id);
            std::erase_if(in, [&](const auto& x) { return std::ranges::find(*takes, x.first) == takes->end(); });
            return operation(id, key, n.type, in);
        }
        const Inputs in = inputs(id);
        share(id, false);
        ask_values(id, port);
        if (n.type == "ComponentExistsExpression")
            if (auto object = asked_object(id, "actor")) asked_parts_.insert(std::move(*object));
        const std::string ask = "[\"ask\"," + json_text(n.type) + "," + json_text(port) + "," + object(in) + "]";
        // 0 is the game's own answer without a match. So a server from before this question still takes the map.
        if (n.type == "R15NetServerTimeModExpression") return push(id, key, "[\"op\",\"AddNumbers\",{}," + ask + "]", depth_of(in));
        return push(id, key, ask, depth_of(in));
    }

    // "Select ... by ...": the output beside the first list entry that equals the input, else `dflt`. nullopt: how long its
    // lists are is worked out while the script runs.
    std::optional<std::string> choice(u32 id, const GraphNode& n, const std::string& key, const char* select) {
        struct List {
            const char *name, *equal;
        };
        static constexpr List lists[] = {{"int", "EqualInteger"}, {"symbol", "EqualSymbol"}, {"real", "EqualOrNotANumber"}};
        if (i_.fed(id, "inputtype")) return std::nullopt;
        const Literal* type = i_.literal(id, "inputtype");
        const u64      kind = type == nullptr ? 0 : type->bits;
        if (kind >= std::size(lists)) return std::nullopt;
        const std::string name = lists[kind].name, used_port = name + "array_used";
        const Literal*    used = i_.literal(id, used_port);
        if (i_.fed(id, used_port) || i_.literal(id, used_port + ".fparam") != nullptr || (used != nullptr && used->bits > 16)) return std::nullopt;

        const std::string none_asked = kind == 0 ? int_input(0) : kind == 1 ? symbol_input(kNobody) : "{\"r\":0}";
        const std::string no_output = n.type == "SelectSymbolExpression" ? symbol_input(kNobody) : n.type == "SelectStringExpression" ? "{\"t\":\"\"}" : n.type == "SelectRealExpression" ? "{\"r\":0}" : int_input(0);
        const auto        given = [&](const std::string& port, const std::string& otherwise) { return input(id, port).value_or(otherwise); };
        std::string       out = given("dflt", no_output);
        const std::string asked = given(name + "input", none_asked);
        for (u64 k = used == nullptr ? 0 : used->bits; k-- > 0;) {
            const std::string at = "_" + std::to_string(k) + "_value";
            const std::string hit = operation(id, key + "=" + std::to_string(k), lists[kind].equal, {{"a", asked}, {"b", given(name + "array" + at, none_asked)}});
            out = operation(id, key + "?" + std::to_string(k), select, {{"condition", hit}, {"if true", given("outputarray" + at, no_output)}, {"if false", out}});
        }
        return out;
    }

    std::string call_result(u32 id, const GraphNode& n, const std::string& port) {
        const GraphFunction* f = i_.called(n);
        if (f != nullptr) {
            for (std::size_t k = 0; k < f->params.size(); ++k) {
                const std::string& name = f->params[k].name;
                const bool         part = port.size() == name.size() + 2 && port.starts_with(name) && port[name.size()] == '.';
                if (port != name && !part) continue;
                if (k >= kMostParameters) break;
                const std::string whole = push(id, "out:" + node_name(id) + ":" + std::to_string(k), "[\"out\",\"" + node_name(id) + "\"," + std::to_string(k) + "]");
                results_.emplace_back(*value_in(whole), id);
                return part ? lane(id, whole, lane_number(std::string_view(port).substr(name.size() + 1))) : whole;
            }
        }
        gap(id, "A result of this call is used that its function doesn't have among its first 12 inputs and outputs.");
        return int_input(0);
    }

    // A helper node or a game class the scripts carry themselves: its row's steps, one by one.
    std::string helper(u32 id, const NodeTypeInfo& e, const std::string& port) {
        std::vector<std::string> ports, done;
        for (const CatalogPort& p : e.ports) {
            if (!p.output) ports.push_back(p.name);
        }
        const auto give_up = [&] {
            gap(id, "A server can't work out '" + e.friendly + "' yet.");
            return int_input(0);
        };
        const auto operand = [&](std::string_view word) -> std::optional<std::string> {
            const bool  step = word.starts_with('#');
            std::size_t k = 0;
            const auto  digits = word.substr(step ? 1 : 0);
            if (std::from_chars(digits.data(), digits.data() + digits.size(), k).ec != std::errc{} || k >= (step ? done.size() : ports.size())) return std::nullopt;
            return step ? done[k] : input(id, ports[k]).value_or(int_input(0));
        };
        for (std::size_t s = 0; s < e.steps.size(); ++s) {
            std::vector<std::string> words;
            for (std::size_t at = 0; at < e.steps[s].size();) {
                const std::size_t end = std::min(e.steps[s].find(' ', at), e.steps[s].size());
                words.push_back(e.steps[s].substr(at, end - at));
                at = end + 1;
            }
            if (words.empty()) return give_up();
            const std::string& op = words[0];
            if (words.size() == 2 && (op == "f" || op == "i" || op == "q")) {
                u64 bits = 0;
                std::from_chars(words[1].data(), words[1].data() + words[1].size(), bits, 16);
                done.push_back(op == "f" ? real_input(id, bits) : op == "i" ? int_input(static_cast<i64>(bits)) : symbol_input(bits));
                continue;
            }
            const auto known = step_operators().find(op);
            if (known == step_operators().end() || known->second.inputs.size() != words.size() - 1) return give_up();
            Inputs in;
            for (std::size_t k = 1; k < words.size(); ++k) {
                auto x = operand(words[k]);
                if (!x) return give_up();
                in.emplace_back(known->second.inputs[k - 1], std::move(*x));
            }
            done.push_back(operation(id, node_name(id) + "#" + std::to_string(s), known->second.name, in));
        }
        const auto row = std::ranges::find(e.results, port, &std::pair<std::string, std::string>::first);
        if (row != e.results.end()) {
            if (auto x = operand(row->second)) return *x;
        } else if (!done.empty() && e.results.empty()) {
            return done.back();
        }
        return give_up();
    }

    // ---- steps

    int add_step(std::string id, std::string what, Inputs in = {}, std::vector<int> next = {}, std::string more = {}) {
        steps_.push_back({std::move(id), std::move(what), std::move(in), std::move(next), std::move(more)});
        return static_cast<int>(steps_.size()) - 1;
    }

    bool is_cut(u32 id) const {
        const GraphNode& n = i_.node(id);
        const StepType&  t = i_.step(id);
        if (half_.is_sink(id) || takes_time(n, t.info->role)) return false;
        return is_send(n) || t.info->role == NodeRole::CallExternal || n.raw || t.group != Group::Flow;
    }

    // The program's step for what a link into `id` reaches, past the steps the server doesn't need; -1: nothing more.
    int follow(std::optional<u32> to) {
        std::unordered_set<u32> seen;
        while (to && half_.keeps(*to) && seen.insert(*to).second) {
            const u32        id = *to;
            const GraphNode& n = i_.node(id);
            const NodeRole   role = i_.role(id);
            if (n.clip || (!goes_on(role) && !is_server_test(n) && !is_cut(id))) return step_of(id);
            if (is_server_test(n)) {
                to = exit_of(id, i_.yes_no(id).first);
                continue;
            }
            std::map<int, u32> outs;
            for (const Link& l : Index::rows(i_.outs, id)) {
                if (half_.keeps(l.to) && l.exit >= 0) outs.emplace(l.exit, l.to);
            }
            if (!goes_on(role)) {
                if (outs.size() > 1 || (!outs.empty() && !outs.contains(0)))
                    note(id, "It is only for the players, but its exits lead to different steps of the server; the server takes the first one.");
                else if (!outs.empty() && can_wait(n))
                    note(id, "It is only for the players and takes time; the server doesn't wait here. Put a Delay beside it.");
            }
            to = outs.empty() ? std::nullopt : std::optional(outs.begin()->second);
        }
        return -1;
    }

    static bool can_wait(const GraphNode& n) {
        static const std::regex wait("^(wait|block|sync)|waitfor|waituntil", std::regex::icase);
        return std::ranges::any_of(n.literals, [&](const auto& l) { return l.second.bits != 0 && !l.first.ends_with("fparam") && std::regex_search(l.first, wait); });
    }

    int step_of(u32 id) {
        const auto [at, fresh] = steps_at_.try_emplace(id, static_cast<int>(steps_.size()));
        if (fresh) {
            add_step(node_name(id), i_.node(id).type);
            todo_.emplace_back(id, at->second);
        }
        return at->second;
    }

    std::optional<u32> exit_of(u32 id, int exit) const {
        for (const Link& l : Index::rows(i_.outs, id)) {
            if (l.exit == exit) return l.to;
        }
        return std::nullopt;
    }
    int after(u32 id, int exit = 0) { return follow(exit_of(id, exit)); }
    int first_exit(u32 id) const {
        const auto& exits = node_exits(i_.node(id), *i_.step(id).info);
        return exits.empty() ? 0 : static_cast<int>(exits.front().ordinal);
    }

    void add_input(u32 id, Inputs& in, const std::string& port, const std::string& as = {}) {
        if (auto x = input(id, port)) in.emplace_back(as.empty() ? port : as, std::move(*x));
    }

    bool by_component(u32 id, const std::string& port, VarKind kind) const {
        if (i_.fed(id, port) || i_.literal(id, port) != nullptr || i_.literal(id, port + ".fparam") != nullptr) return false;
        return std::ranges::any_of(vector_components(kind), [&](char axis) {
            const std::string one = port + "." + axis;
            return i_.fed(id, one) || i_.literal(id, one) != nullptr || i_.literal(id, one + ".fparam") != nullptr;
        });
    }

    void write_step(u32 id, int at) {
        const GraphNode&    n = i_.node(id);
        const NodeTypeInfo& e = *i_.step(id).info;
        if (n.raw) return gap(id, "The editor can't read this step, so it can't be given to a server.");
        if (!e.unsupported.empty()) return gap(id, e.unsupported);
        for (const RawEdge& r : i_.g.raw_edges) {
            if (r.t.from == lowered_id(n) && r.t.to.slot() != 1) gap(id, "It leaves by an exit the editor has no name for.");
        }
        Step s{node_name(id), n.type, {}, {}, {}};
        if (n.clip) {
            write_clip(id, at, std::move(s));
            return;
        }
        fill(id, s);
        put(at, std::move(s));
    }
    void put(int at, Step s) { steps_[static_cast<std::size_t>(at)] = std::move(s); }

    void fill(u32 id, Step& s) {
        const GraphNode& n = i_.node(id);
        switch (i_.role(id)) {
            case NodeRole::Branch: {
                const auto [yes, no] = i_.yes_no(id);
                add_input(id, s.in, "condition");
                s.next = {after(id, yes), after(id, no)};
                return;
            }
            case NodeRole::SetVariable: return fill_set(id, s);
            case NodeRole::CallFunction: return fill_call(id, s);
            case NodeRole::CallExternal: return fill_external(id, s);
            case NodeRole::SetParam: return fill_output(id, s);
            case NodeRole::PlayTimeline: return fill_timeline(id, s);
            case NodeRole::Switch: return fill_switch(id, s);
            case NodeRole::Limit: return fill_limit(id, s);
            case NodeRole::SetVariableByName: return fill_by_name(id, s);
            case NodeRole::WaitEvent:
                if (i_.fed(id, "event")) gap(id, "It waits for an event whose name is worked out while the script runs; a server needs a set name.");
                add_input(id, s.in, "event");
                if (i_.fed(id, "actor") || i_.setting(id, "actor") != 0) add_input(id, s.in, "actor");
                s.next = {after(id, first_exit(id))};
                return;
            case NodeRole::Fork: {
                int most = 1;
                for (const CatalogExit& x : node_exits(n, *i_.step(id).info)) most = std::max(most, static_cast<int>(x.ordinal));
                int then = after(id, 0);
                for (int k = most; k > 1; --k) then = add_step(s.id + "." + std::to_string(k), "Fork", {}, {then, after(id, k)});
                s.next = {then, after(id, 1)};
                return;
            }
            case NodeRole::Toggle: s.next = {after(id, 0), after(id, 1)}; s.every_exit = true; return;
            case NodeRole::Random:
            case NodeRole::Shuffle: {
                u64 outputs = 0;
                for (const CatalogExit& x : node_exits(n, *i_.step(id).info)) outputs = std::max<u64>(outputs, x.ordinal + 1);
                outputs = i_.setting(id, "outputs", outputs);
                const u64 most = i_.role(id) == NodeRole::Shuffle ? kMostShuffleExits : kMostExits;
                if (outputs == 0 || outputs > most) return gap(id, "It has more exits than a server takes (" + std::to_string(most) + ").");
                for (u64 k = 0; k < outputs; ++k) s.next.push_back(after(id, static_cast<int>(k)));
                s.every_exit = true;
                if (i_.role(id) == NodeRole::Shuffle && i_.setting(id, "reshuffle") == 0) note(id, "The server deals a new order after each round, though Reshuffle is off.");
                return;
            }
            case NodeRole::While:
            case NodeRole::Repeat:
            case NodeRole::ForLoop:
            case NodeRole::Join:
            case NodeRole::WaitUntil:
                add_input(id, s.in, i_.role(id) == NodeRole::ForLoop || i_.role(id) == NodeRole::Join ? "count" : i_.role(id) == NodeRole::Repeat ? "value" : "condition");
                s.next = {after(id, 0), after(id, 1)};
                return;
            default: break;
        }
        s.in = inputs(id);
        if (n.type == "SubScriptNode") {   // the game names the script it runs after the step's own number
            char name[32];
            std::snprintf(name, sizeof name, "script_%08llx", static_cast<unsigned long long>(lowered_id(n).raw));
            s.in.emplace_back("component", "{\"s\":\"" + hex16(static_cast<u64>(rad_hash(name))) + "\"}");
        }
        if (n.type == "R15NetPooledActorCreateNode" && half_.is_unasked(id)) {
            s.in.emplace_back("unasked", kTrue);
            note(id, "The server and every player's game would each make this object, so the server leaves it out. Put \"am I the server\" before it.");
        }
        for (const Link& l : Index::rows(i_.outs, id)) {
            if (l.exit < 0) continue;
            if (l.exit >= static_cast<int>(kMostExits)) return gap(id, "It has more exits than a server takes (256).");
            if (s.next.size() <= static_cast<std::size_t>(l.exit)) s.next.resize(static_cast<std::size_t>(l.exit) + 1, -1);
            s.next[static_cast<std::size_t>(l.exit)] = follow(l.to);
        }
        share(id, true);
        const Group g = i_.step(id).group;
        if (g != Group::Objects) return;
        const Half::Object x = half_.object_of(id);
        if (x.own) switches_own_ = true;
        else if (x.id) switched_.insert(*x.id);
        else {
            switches_any_ = true;
            if (std::optional<AskedObject> o = held_object(id)) held_.try_emplace(std::move(*o));
        }
    }

    // The object of a step that takes it from a variable.
    std::optional<AskedObject> held_object(u32 id) const {
        for (const char* port : kObjectPorts)
            if (std::optional<AskedObject> o = asked_object(id, port); o && !o->variable.empty()) return o;
        return {};
    }

    u32 wall_use(u32 id) const {
        std::optional<u64> part = i_.number(id, {"type"});
        if (part == 0 || part == kNobody) part = i_.number(id, {"component"});
        return script::wall_use(i_.node(id).type, part);
    }

    void use_walls(u32 id, u32 use) {
        if (use == 0) return;
        if (const Half::Object x = half_.object_of(id); x.own || x.id) walls_[x.own ? 0 : *x.id] |= use;
        else if (std::optional<AskedObject> o = held_object(id)) held_[std::move(*o)] |= use;
    }

    void fill_set(u32 id, Step& s) {
        const GraphNode& n = i_.node(id);
        const auto       it = i_.variables.find(n.variable);
        if (it == i_.variables.end()) return gap(id, "It sets no variable; pick one on the node.");
        const GraphVariable& v = *it->second;
        const int            then = after(id, first_exit(id));
        if (v.kind == VarKind::AssetElement) {
            const DataLink*     whole = i_.wire(id, "value");
            const VariableRead* read = i_.read(id, "value");
            const std::string   from = read != nullptr ? read->variable : whole != nullptr ? i_.node(whole->from).variable : std::string();
            int                 next = then;
            for (std::size_t k = std::size(kAssetElementParts); k-- > 0;) {
                const std::string part(kAssetElementParts[k]);
                Inputs            in;
                if (!from.empty()) in.emplace_back("value", variable_value(id, from, part));
                else add_input(id, in, "value." + part, "value");
                const std::string more = ",\"var\":" + std::to_string(variable(id, n.variable, part));
                if (k > 0) next = add_step(s.id + "." + part, "SetVariable", std::move(in), {next}, more);
                else s = {s.id, "SetVariable", std::move(in), {next}, more};
            }
            return;
        }
        if (by_component(id, "value", v.kind)) {
            for (const char axis : vector_components(v.kind)) add_input(id, s.in, std::string("value.") + axis);
        } else {
            add_input(id, s.in, "value");
        }
        if (const Literal* l = i_.literal(id, "value"); l != nullptr && v.kind == VarKind::String && l->text.size() > kMostText && !i_.fed(id, "value")) {
            std::string shorter = l->text.substr(0, kMostText);   // the game's variable holds no more either
            while (!shorter.empty() && !is_utf8(shorter)) shorter.pop_back();
            s.in = {{"value", "{\"t\":" + json_text(shorter) + "}"}};
            gaps_.erase(id);
        }
        s.next = {then};
        s.more = ",\"var\":" + std::to_string(variable(id, n.variable));
        if (!n.listener) return;
        // the steps that wait for this variable to change start through an event only this script knows, before the store
        const u64    event = static_cast<u64>(rad_hash("server_program/" + hex16(n.listener->node) + "/" + hex16(n.listener->key)));
        const Inputs      compared = {{"a", variable_value(id, n.variable, {})}, {"b", s.in.empty() ? int_input(0) : s.in.front().second}};
        const std::string changed = differs(id, v.kind, compared);
        const int         store = add_step(s.id + ".set", "SetVariable", std::move(s.in), std::move(s.next), std::move(s.more));
        const int         send = add_step(s.id + ".send", "SendEvent", {{"event", symbol_input(event)}}, {store});
        s = {s.id, "Branch", {{"condition", changed}}, {send, store}, {}};
        if (!change_starts_.insert(event).second) return;
        const int start = follow(n.listener->start);
        if (start >= 0) starts_.push_back({"{\"on\":\"event\",\"event\":\"" + hex16(event) + "\",\"step\":", start, ",\"limit\":{\"i\":1}}", event});
    }

    std::string differs(u32 id, VarKind kind, const Inputs& in) {
        switch (kind) {
            case VarKind::Int: return operation(id, {}, "NotEqualInteger", in);
            case VarKind::Real: return operation(id, {}, "NotEqualNumber", in);
            case VarKind::Symbol:
            case VarKind::SoundSymbol: return operation(id, {}, "NotEqualSymbol", in);
            case VarKind::Actor: return operation(id, {}, "Not", {{"value", operation(id, {}, "SameActor", in)}});
            case VarKind::Flag:
            case VarKind::Bool:
                return operation(id, {}, "NotEqualInteger",
                                 {{"a", operation(id, {}, "BoolToInteger", {{"value", in[0].second}})}, {"b", operation(id, {}, "BoolToInteger", {{"value", in[1].second}})}});
            default: break;
        }
        gap(id, "Steps wait for this variable to change; a server can do that for whole numbers, numbers, yes/no, names and objects.");
        return int_input(0);
    }

    // Arguments given number by number are gathered in helper variables first, so the call becomes the last of a row of steps.
    void call_after(Step& s, std::vector<Step> before) {
        if (before.empty()) return;
        const std::string id = s.id;
        int               next = add_step(s.id, s.what, std::move(s.in), std::move(s.next), std::move(s.more));
        for (std::size_t k = before.size(); k-- > 1;) {
            before[k].next = {next};
            next = add_step(before[k].id, before[k].what, std::move(before[k].in), std::move(before[k].next), std::move(before[k].more));
        }
        s = std::move(before.front());
        s.next = {next};
    }
    std::string gather(u32 id, const std::string& port, VarKind kind, std::vector<Step>& before) {
        Inputs in;
        for (const char axis : vector_components(kind)) add_input(id, in, port + "." + axis, std::string("value.") + axis);
        const std::string name = node_name(id) + "." + std::to_string(before.size() + 1);
        const std::string v = std::to_string(helper_variable("~" + name, type_name(kind)));
        before.push_back({name, "SetVariable", std::move(in), {}, ",\"var\":" + v});
        return push(id, "var:" + v, "[\"var\"," + v + "]");
    }

    int function_row(std::size_t k) {
        const auto [at, fresh] = functions_at_.try_emplace(k, static_cast<int>(functions_.size()));
        if (fresh) functions_.push_back(k);
        return at->second;
    }

    void fill_call(u32 id, Step& s) {
        const GraphNode&     n = i_.node(id);
        const GraphFunction* f = i_.called(n);
        if (f == nullptr) return gap(id, "It calls no function; pick one on the node.");
        std::vector<Step> before;
        for (std::size_t k = 0; k < f->params.size(); ++k) {
            const FunctionParamDecl& p = f->params[k];
            const bool               parts = by_component(id, p.name, p.kind);
            if (!parts && !i_.fed(id, p.name) && i_.literal(id, p.name) == nullptr && i_.literal(id, p.name + ".fparam") == nullptr) continue;
            if (k >= kMostParameters) return gap(id, "The function it calls has more than 12 inputs and outputs; a server takes 12.");
            if (parts) s.in.emplace_back("p" + std::to_string(k), gather(id, p.name, p.kind, before));
            else add_input(id, s.in, p.name, "p" + std::to_string(k));
        }
        s.next = {after(id, first_exit(id))};
        s.more = ",\"fn\":" + std::to_string(function_row(static_cast<std::size_t>(f - i_.g.functions.data())));
        call_after(s, std::move(before));
    }

    void fill_external(u32 id, Step& s) {
        if (const Literal* l = i_.literal(id, "actor.nodefparam")) s.in.emplace_back("actor", param_value(id, l->bits, false));
        else add_input(id, s.in, "actor");
        add_input(id, s.in, "function");
        if (i_.fed(id, "target") || i_.setting(id, "target", kNobody) != kNobody) add_input(id, s.in, "target", "component");
        s.in.emplace_back("wait", i_.setting(id, "wait") != 0 ? kTrue : kFalse);

        std::map<std::size_t, std::pair<u64, std::string>> args;   // place -> the parameter's name hash, the port
        for (const auto& port : set_ports(id)) {
            std::string whole = port;
            if (const std::size_t dot = port.rfind('.'); dot != std::string::npos && lane_number(std::string_view(port).substr(dot + 1)) >= 0) whole = port.substr(0, dot);
            if (const auto a = parse_external_arg_port(whole)) args[a->first] = {a->second, whole};
        }
        // the game passes values by name; a program passes them by place in the function that is called
        const auto        called = m_.parameters.find(i_.setting(id, "function"));
        std::vector<Step> before;
        std::size_t       next_place = 0;
        for (const auto& [position, arg] : args) {
            std::size_t place = next_place++;
            bool        reads_real = false;
            if (called != m_.parameters.end()) {
                const auto at = std::ranges::find(called->second, arg.first, &ServerParameter::name);
                if (at == called->second.end()) continue;
                place = static_cast<std::size_t>(at - called->second.begin());
                reads_real = at->kind == VarKind::Real;
            }
            if (place >= kMostParameters) return gap(id, "The function it calls has more than 12 inputs and outputs; a server takes 12.");
            const std::string to = "p" + std::to_string(place);
            if (const Literal* vector = i_.literal(id, arg.second + ".vector")) s.in.emplace_back(to, gather(id, arg.second, static_cast<VarKind>(vector->bits), before));
            else if (const Literal* l = i_.literal(id, arg.second); reads_real && l != nullptr && l->type == PinType::Int && !i_.fed(id, arg.second))
                s.in.emplace_back(to, real_input(id, l->bits));   // the game hands over the bits; a compiled call has them as a whole number
            else add_input(id, s.in, arg.second, to);
        }
        int then = after(id, first_exit(id));
        for (const VariableRead* r : Index::rows(i_.reads, id)) {
            const auto result = parse_external_out_port(r->port);
            if (!result) continue;
            if (called == m_.parameters.end()) return gap(id, "It takes back a result from a function no script of the map has.");
            const auto at = std::ranges::find(called->second, result->second, &ServerParameter::name);
            if (at == called->second.end()) continue;   // the game leaves the variable as it was
            const std::string place = std::to_string(at - called->second.begin());
            if (at - called->second.begin() >= static_cast<std::ptrdiff_t>(kMostParameters)) return gap(id, "The function it calls has more than 12 inputs and outputs; a server takes 12.");
            const std::string value = push(id, "out:" + s.id + ":" + place, "[\"out\",\"" + s.id + "\"," + place + "]");
            results_.emplace_back(*value_in(value), id);
            then = add_step(s.id + ".result" + std::to_string(result->first), "SetVariable", {{"value", value}}, {then}, ",\"var\":" + std::to_string(variable(id, r->variable)));
        }
        s.next = {then};
        call_after(s, std::move(before));
    }

    void fill_output(u32 id, Step& s) {
        const auto place = param_at(id, i_.setting(id, "output.fparam"));
        if (!place) return;
        const GraphNode&            n = i_.node(id);
        const VectorFunctionOutput* vector = vector_function_output(n.type);
        if (vector == nullptr && !vector_components(place->kind).empty()) return gap(id, "It sets one number of a vector output; set the whole vector.");
        std::vector<Step> before;
        if (vector != nullptr && by_component(id, "value", vector->kind)) s.in.emplace_back("value", gather(id, "value", vector->kind, before));
        else add_input(id, s.in, "value");
        s.next = {after(id, first_exit(id))};
        s.more = ",\"param\":" + std::to_string(place->index);
        call_after(s, std::move(before));
    }

    void fill_switch(u32 id, Step& s) {
        const auto& exits = node_exits(i_.node(id), *i_.step(id).info);
        const auto  exit = [&](const std::string& port) {
            const auto x = std::ranges::find(exits, i_.setting(id, port), &CatalogExit::name_hash);
            return x == exits.end() ? -1 : static_cast<int>(x->ordinal);
        };
        add_input(id, s.in, "value");
        const auto row = [&](u64 key, int to) {
            return "[\"" + hex16(key) + "\"," + std::to_string(to) + "]";
        };
        s.more = ",\"cases\":[";
        for (std::size_t k = 0; k < switch_case_count(i_.node(id)); ++k) {
            const u64 key = i_.setting(id, switch_case_port(k, "key"));
            if (key != kNobody) s.more += row(key, exit(switch_case_port(k, "pin"))) + ",";
        }
        s.more += row(kNobody, exit("default")) + "]";
        for (const CatalogExit& x : exits) {
            if (x.ordinal >= kMostExits) return gap(id, "It has more exits than a server takes (256).");
            if (s.next.size() <= x.ordinal) s.next.resize(x.ordinal + 1, -1);
            s.next[x.ordinal] = after(id, static_cast<int>(x.ordinal));
        }
    }

    // The first `count` arrivals leave by exit 0, all later ones by exit 1.
    void fill_limit(u32 id, Step& s) {
        const int         v = helper_variable("~" + s.id, "int");
        const std::string runs = push(id, "var:" + std::to_string(v), "[\"var\"," + std::to_string(v) + "]");
        const std::string more = operation(id, "more:" + s.id, "AddIntegers", {{"a", runs}, {"b", int_input(1)}});
        const std::string below = operation(id, "below:" + s.id, "LessInteger", {{"a", runs}, {"b", int_input(static_cast<i64>(i_.setting(id, "count")))}});
        const int         count = add_step(s.id + ".count", "SetVariable", {{"value", more}}, {after(id, 0)}, ",\"var\":" + std::to_string(v));
        s.what = "Branch";
        s.in = {{"condition", below}};
        s.next = {count, after(id, 1)};
    }

    void fill_by_name(u32 id, Step& s) {
        const int then = after(id, first_exit(id));
        s.what = "Switch";
        add_input(id, s.in, "name", "value");
        s.next = {then};
        s.more = ",\"cases\":[";
        const std::string to = i_.setting(id, "value") != 0 ? kTrue : kFalse;
        for (const GraphVariable& v : i_.g.variables) {
            if (v.kind != VarKind::Flag) continue;
            const std::string k = std::to_string(s.next.size());
            s.more += (s.next.size() > 1 ? ",[\"" : "[\"") + hex16(variable_key(v)) + "\"," + k + "]";
            s.next.push_back(add_step(s.id + "." + k, "SetVariable", {{"value", to}}, {then}, ",\"var\":" + std::to_string(variable(id, v.name))));
        }
        s.more += "]";
        if (s.next.size() > kMostExits) gap(id, "The script has more than 255 yes/no variables; a server can't pick among so many by name.");
    }

    // The flag of a timeline that one of its parts can end early; -1: none can. The parts' threads see it, and what follows too.
    int abort_flag(u32 timeline) {
        const auto aborts = [&](const PlayLink& p) { return p.from == timeline && i_.nodes.contains(p.to) && i_.node(p.to).type == kTimelineAbort; };
        return std::ranges::any_of(i_.g.plays, aborts) ? helper_variable("~" + node_name(timeline) + ".ended", "flag") : -1;
    }
    int abort_flag_of_clip(u32 clip) {
        const auto play = std::ranges::find(i_.g.plays, clip, &PlayLink::to);
        return play == i_.g.plays.end() ? -1 : abort_flag(play->from);
    }
    std::string flag_value(u32 id, int v) { return push(id, "var:" + std::to_string(v), "[\"var\"," + std::to_string(v) + "]"); }

    // One round of a loop holds every clip's thread, so what follows waits for all of them, as in the game.
    void fill_timeline(u32 id, Step& s) {
        const int        ended = abort_flag(id);
        std::vector<int> clips;
        for (const PlayLink& p : i_.g.plays) {
            if (p.from != id) continue;
            const bool lasts = i_.nodes.contains(p.to) && i_.node(p.to).clip.has_value();
            clips.push_back(half_.keeps(p.to) ? follow(p.to) : lasts ? clip_wait(p.to) : -1);
        }
        std::erase(clips, -1);
        // The first clip's thread begins the others, so all begin in the same frame, on threads in the game's order.
        int body = clips.empty() ? -1 : clips.front();
        for (std::size_t k = clips.size(); k-- > 1;) body = add_step(s.id + "." + std::to_string(k), "Fork", {}, {body, clips[k]});

        int then = after(id, 0);
        for (const Link& l : Index::rows(i_.outs, id)) {
            if (l.exit <= 0 || !half_.keeps(l.to)) continue;
            const int early = follow(l.to);
            if (early == then) continue;
            if (l.exit > 1 || ended < 0) {
                gap(id, "One of its parts can end it by an exit a server doesn't know.");
                return;
            }
            then = add_step(s.id + ".exit", "Branch", {{"condition", flag_value(id, ended)}}, {early, then});
        }
        s.what = "ForLoop";
        s.in = {{"count", int_input(1)}};
        s.next = {body, then};
        if (ended < 0) return;
        const int loop = add_step(s.id, s.what, std::move(s.in), std::move(s.next));
        s = {s.id + ".begin", "SetVariable", {{"value", kFalse}}, {loop}, ",\"var\":" + std::to_string(ended)};
    }

    static std::string seconds(i64 us) { return "{\"r\":" + number_text(static_cast<float>(static_cast<double>(us) / 1e6)) + "}"; }
    std::string since_start(u32 id) { return push(id, "since", "[\"op\",\"TimeSinceThreadSpawn\",{}]"); }

    // Waits until a time of the timeline, or until a part has ended it early.
    int wait_for(u32 id, const std::string& name, i64 us, int ended, int then) {
        if (ended < 0) return add_step(name, "DelayNode", {{"time", seconds(us)}}, {then});
        const std::string reached = operation(id, {}, "GreaterOrEqualNumber", {{"a", since_start(id)}, {"b", seconds(us)}});
        const int         test = add_step(name + ".test", "Branch", {{"condition", reached}}, {then});
        return add_step(name, "WaitUntil", {{"condition", operation(id, {}, "Or", {{"a", reached}, {"b", flag_value(id, ended)}})}}, {test});
    }
    int clip_wait(u32 id) { return wait_for(id, node_name(id) + ".end", i_.node(id).clip->end_us, abort_flag_of_clip(id), -1); }

    // The curve at the timeline's present frame, as the compiled script samples it: between two keys a cubic Bezier over the
    // values key, out, next in, next key; before the first and after the last key the key itself.
    std::string on_curve(u32 id, const ClipCurve& curve, float fps) {
        const auto calc = [&](std::string_view name, std::string a, std::string b) { return operation(id, {}, name, {{"a", std::move(a)}, {"b", std::move(b)}}); };
        const auto real = [&](float v) { return real_input(id, std::bit_cast<u32>(v)); };
        const auto pick = [&](std::string when, std::string yes, std::string no) {
            return operation(id, {}, "SelectNumber", {{"condition", std::move(when)}, {"if true", std::move(yes)}, {"if false", std::move(no)}});
        };
        if (curve.keys.empty()) return real(0);
        std::string frame = calc("MultiplyNumbers", since_start(id), real(fps));
        frame = pick(calc("GreaterNumber", frame, real(curve.hi)), real(curve.hi), frame);
        frame = pick(calc("LessNumber", frame, real(curve.lo)), real(curve.lo), frame);
        std::string out = real(curve.keys.back().value);
        for (std::size_t k = curve.keys.size(); k-- > 0;) {
            const CurveKey& to = curve.keys[k];
            std::string     value = real(to.value);
            if (k > 0) {
                const CurveKey& from = curve.keys[k - 1];
                const float     length = to.frame - from.frame;
                const float     one = 3 * (from.out_value - from.value), two = 3 * (from.value - 2 * from.out_value + to.in_value);
                const float     three = to.value - from.value - one - two;
                const std::string t = calc("DivideNumbers", calc("SubtractNumbers", frame, real(from.frame)), real(length != 0 ? length : 1));
                value = calc("AddNumbers", calc("MultiplyNumbers", t, real(three)), real(two));
                value = calc("AddNumbers", calc("MultiplyNumbers", t, value), real(one));
                value = calc("AddNumbers", calc("MultiplyNumbers", t, value), real(from.value));
            }
            out = pick(calc("GreaterNumber", frame, real(to.frame)), out, value);
        }
        return out;
    }
    void fill_clip(u32 id, Step& s) {
        const NodeClip& c = *i_.node(id).clip;
        fill(id, s);
        for (const ClipCurve& curve : c.curves) {
            const std::string port = curve.port;
            std::erase_if(s.in, [&](const auto& row) { return row.first == port; });
            s.in.push_back({port, on_curve(id, curve, c.fps)});
        }
    }

    // A part of a timeline runs from its start to its end. Most steps of the game act once and then hold their place; the ones
    // of acts_every_frame and a stored variable do it again in every frame.
    void write_clip(u32 id, int at, Step s) {
        const NodeClip& c = *i_.node(id).clip;
        const int         ended = abort_flag_of_clip(id);
        const std::string name = s.id;
        const int         work = add_step(name, s.what);
        const NodeRole    role = i_.role(id);
        if (role != NodeRole::SetVariable && role != NodeRole::SetVariableByName && s.what != kTimelineAbort && !acts_every_frame(s.what)) {
            fill_clip(id, s);
            std::string over = operation(id, {}, "GreaterOrEqualNumber", {{"a", since_start(id)}, {"b", seconds(c.end_us)}});
            if (ended >= 0) over = operation(id, {}, "Or", {{"a", over}, {"b", flag_value(id, ended)}});
            s.next = {add_step(name + ".end", "WaitUntil", {{"condition", over}})};
            put(work, std::move(s));
            const int start = wait_for(id, name + ".start", c.start_us, ended, work);
            std::swap(steps_[static_cast<std::size_t>(at)], steps_[static_cast<std::size_t>(start)]);
            return;
        }
        std::string open = operation(id, {}, "LessNumber", {{"a", since_start(id)}, {"b", seconds(c.end_us)}});
        if (ended >= 0) open = operation(id, {}, "And", {{"a", open}, {"b", operation(id, {}, "Not", {{"value", flag_value(id, ended)}})}});
        const int         frame = add_step(name + ".frame", "WaitAFrameNode", {}, {work});
        const int         next = add_step(name + ".open", "Branch", {{"condition", open}}, {frame});
        if (s.what == kTimelineAbort) {
            const int last = add_step(name + ".last", "WaitAFrameNode");
            const int end = add_step(name + ".ended", "SetVariable", {{"value", kTrue}}, {last}, ",\"var\":" + std::to_string(ended));
            s.what = "Branch";
            add_input(id, s.in, "abort", "condition");
            s.next = {end, next};
        } else {
            fill_clip(id, s);
            s.next = {next};
        }
        put(work, std::move(s));
        const int start = wait_for(id, name + ".start", c.start_us, ended, work);
        std::swap(steps_[static_cast<std::size_t>(at)], steps_[static_cast<std::size_t>(start)]);
    }

    // ---- variables all players see

    // nullopt: it is worked out while the script runs.
    std::optional<AskedObject> asked_object(u32 id, const char* port) const {
        const VariableRead* read = i_.read(id, port);
        const DataLink*     wire = i_.wire(id, port);
        const std::string   name = read != nullptr ? read->variable : wire != nullptr && i_.role(wire->from) == NodeRole::GetVariable ? i_.node(wire->from).variable : "";
        if (const auto v = i_.variables.find(name); v != i_.variables.end()) return AskedObject{v->second->initial.value_or(kNobody), v->second->name};
        const std::optional<u64> x = i_.number(id, {port});
        if (!x) return std::nullopt;
        return AskedObject{*x == kNobody ? 0 : *x, {}};
    }

    // The level gives a variable its object only as long as no step sets it.
    bool is_set(const std::string& variable) const {
        return std::ranges::any_of(i_.nodes, [&](const auto& row) {
            const NodeRole role = i_.role(row.first);
            if (role == NodeRole::SetVariable) return row.second->variable == variable;
            return role == NodeRole::CallExternal && std::ranges::any_of(Index::rows(i_.reads, row.first), [&](const VariableRead* r) { return r->variable == variable && parse_external_out_port(r->port); });
        });
    }

    void ask_values(u32 id, std::string_view output) {
        for (const ComponentValue& v : kComponentValues) {
            if (v.step != i_.node(id).type || v.output != output) continue;
            const std::vector<std::string> ports = set_ports(id);
            const auto                     has = [&](std::string_view port) { return std::ranges::find(ports, port) != ports.end(); };
            for (const char* port : {"actor", "actorname", "actorb"}) {
                if (std::string_view(port) == "actor" ? has("actorname") : !has(port)) continue;
                std::optional<AskedObject> of = asked_object(id, port);
                if (v.type == "CR15SpawnPointCR") of.reset();   // asked for by team and number
                if (of && !of->variable.empty() && (is_set(of->variable) || m_.sets_any || m_.set_elsewhere.contains(variable_key(*i_.variables.find(of->variable)->second)))) of.reset();
                asked_values_.insert({&v, std::move(of)});
            }
        }
    }

    void share(u32 id, bool written) {
        static const std::map<std::string_view, VarKind> kinds = {{"Flag", VarKind::Flag}, {"Int", VarKind::Int}, {"Real", VarKind::Real}, {"Symbol", VarKind::Symbol}, {"Real4", VarKind::Real4}};
        if (i_.step(id).group != Group::NetVars) return;
        std::string_view type = i_.node(id).type;
        if (!type.starts_with("R15Net")) return;
        type.remove_prefix(6);
        if (type.starts_with("Set")) type.remove_prefix(3);
        const auto kind = kinds.find(type);
        if (kind == kinds.end()) return;
        std::vector<u64> names;
        bool             every = true;
        find_names(id, "name", names, every, 0);
        const auto flag = i_.literal(id, "instanced");
        SharedVar  v{0, kind->second, written, i_.fed(id, "instanced") || (flag != nullptr && flag->bits != 0), std::nullopt, 0};
        if (v.instanced) {
            v.object = i_.number(id, {"actor"});
            if (v.object == kNobody) v.object = 0;
            v.component = i_.number(id, {"componentname"}).value_or(0);
            if (v.component == kNobody) v.component = 0;
        }
        for (const u64 name : names) {
            v.name = name;
            shared_.insert(v);
        }
        if (!written && (i_.fed(id, "localvars") || i_.setting(id, "localvars") != 0))
            if (const auto object = asked_object(id, "actorname"))
                for (const u64 name : names) locals_.insert({name, kind->second, *object});
        if (!every || names.empty()) note(id, "The name of a shared variable is worked out while the script runs, so the map file can't list it.");
    }

    void find_names(u32 id, const std::string& port, std::vector<u64>& names, bool& every, int depth) {
        if (i_.fed(id, port) || depth > 8) {
            every = false;
            return;
        }
        if (const Literal* l = i_.literal(id, port + ".fparam")) {
            const auto p = param_at(id, l->bits);
            const auto in = i_.within.find(id);
            if (!p || in == i_.within.end()) return;
            for (const std::size_t f : in->second) {
                for (const u32 call : Index::rows(i_.callers, i_.g.functions[f].entry)) {
                    if (half_.keeps(call)) find_names(call, i_.g.functions[f].params[p->index].name, names, every, depth + 1);
                }
            }
            return;
        }
        if (const Literal* l = i_.literal(id, port)) names.push_back(l->bits);
    }

    // ---- starts, functions

    struct Listener {
        u32         on{}, host{};
        std::size_t event{};
        int         exit{};
        bool        gated{};
        std::size_t row = ~std::size_t{0};   // its place in stock's list, which the game tests in order
    };

    static bool exits_per_event(const Index& i, u32 id) {
        const GraphNode& n = i.node(id);
        if (n.type != kOnEventType || n.exits.empty() || n.exits.size() != event_count(n)) return false;
        for (std::size_t k = 0; k < n.exits.size(); ++k) {
            if (n.exits[k].ordinal != k || i.setting(id, listener_literal("event", k)) != n.exits[k].name_hash) return false;
        }
        return true;
    }

    // The nodes in the order the game goes through them: by number, stock's entries in stock's order.
    std::vector<u32> node_order() const {
        std::vector<u32> order;
        for (const auto& [id, n] : i_.nodes) order.push_back(id);
        if (!i_.g.entry_order) return order;
        std::map<u64, std::size_t> rank;
        for (std::size_t k = 0; k < i_.g.entry_order->size(); ++k) rank.emplace((*i_.g.entry_order)[k], k);
        const auto rank_of = [&](u32 id) { return rank.find(lowered_id(i_.node(id)).raw); };
        std::vector<std::size_t> slots;
        std::vector<u32>         entries;
        for (std::size_t k = 0; k < order.size(); ++k) {
            if (rank_of(order[k]) == rank.end()) continue;
            slots.push_back(k);
            entries.push_back(order[k]);
        }
        std::ranges::stable_sort(entries, {}, [&](u32 id) { return rank_of(id)->second; });
        for (std::size_t k = 0; k < slots.size(); ++k) order[slots[k]] = entries[k];
        return order;
    }

    std::vector<Listener> listeners(const std::vector<u32>& order) const {
        std::map<u32, std::vector<Listener>> folded, per_exit;
        std::set<u32>                        moved;
        for (const GraphEntryFold& f : i_.g.entry_folds) {
            if (!i_.nodes.contains(f.on_event) || !i_.nodes.contains(f.target) || moved.contains(f.on_event)) continue;
            const std::vector<Link> links = Index::rows(i_.outs, f.on_event);
            if (i_.node(f.on_event).type != kOnEventType || i_.fed(f.on_event, "shouldexecute") || links.size() != 1 || links[0].to != f.target) continue;
            moved.insert(f.on_event);
            for (std::size_t k = 0; k < event_count(i_.node(f.on_event)); ++k) folded[f.target].push_back({f.on_event, f.target, k, links[0].exit, false});
        }
        for (const ExecLink& l : i_.g.links) {
            if (!i_.nodes.contains(l.from) || !i_.nodes.contains(l.to) || !exits_per_event(i_, l.from)) continue;
            moved.insert(l.from);
            per_exit[l.to].push_back({l.from, l.to, l.exit, static_cast<int>(l.exit), i_.fed(l.from, "shouldexecute")});
        }
        std::vector<Listener> out;
        for (const u32 id : order) {
            const GraphNode& n = i_.node(id);
            if (n.type == kOnEventType && !moved.contains(id) && !exits_per_event(i_, id)) {
                for (std::size_t k = 0; k < event_count(n); ++k) out.push_back({id, id, k, first_exit(id), i_.fed(id, "shouldexecute")});
            }
            for (const auto* more : {&folded, &per_exit}) {
                if (const auto it = more->find(id); it != more->end()) out.insert(out.end(), it->second.begin(), it->second.end());
            }
        }
        in_stock_order(out);
        return out;
    }

    // codegen_flow's order_listeners: those with a row of their own in stock's counter list go in its order.
    void in_stock_order(std::vector<Listener>& all) const {
        const std::vector<SaveCounter>& rows = i_.g.save_counters;
        std::vector<bool>               taken(rows.size());
        const auto take = [&](Listener& l, auto&& fits) {
            for (std::size_t r = 0; r < rows.size() && l.row == ~std::size_t{0}; ++r) {
                if (taken[r] || rows[r].variable || rows[r].node != lowered_id(i_.node(l.host)).raw || !fits(rows[r])) continue;
                taken[r] = true;
                l.row = r;
            }
        };
        const auto event = [&](const Listener& l) { return i_.setting(l.on, listener_literal("event", l.event)); };
        for (Listener& l : all) {
            if (l.gated) take(l, [&](const SaveCounter& c) { return c.group == lowered_id(i_.node(l.on)).raw && c.key == event(l); });
        }
        for (Listener& l : all) take(l, [&](const SaveCounter& c) { return c.group != 0 && c.key == event(l); });
        std::vector<std::size_t> slots;
        std::vector<Listener>    own;
        for (std::size_t k = 0; k < all.size(); ++k) {
            if (all[k].row == ~std::size_t{0}) continue;
            slots.push_back(k);
            own.push_back(all[k]);
        }
        std::ranges::stable_sort(own, {}, &Listener::row);
        for (std::size_t k = 0; k < slots.size(); ++k) all[slots[k]] = own[k];
    }

    void write_starts() {
        const std::vector<u32> order = node_order();
        // On Initialize and On Start begin in the order of their full numbers, not in that of the list
        std::vector<u32> by_number = order;
        std::ranges::sort(by_number, {}, [&](u32 id) { return lowered_id(i_.node(id)).raw; });
        for (const auto& [role, on] : {std::pair{NodeRole::OnInitialize, "init"}, std::pair{NodeRole::OnStart, "start"}}) {
            for (const u32 id : by_number) {
                if (i_.role(id) != role) continue;
                starts_.push_back({std::string("{\"on\":\"") + on + "\",\"step\":", half_.keeps(id) ? after(id, first_exit(id)) : -1, "}"});
            }
        }
        for (const u32 id : order) {
            if (i_.role(id) == NodeRole::OnRun) run_.push_back({"{\"step\":", half_.keeps(id) ? after(id, first_exit(id)) : -1, "}"});
            if (i_.role(id) == NodeRole::OnCheckpoint && half_.keeps(id)) note(id, "A server never starts a level from a checkpoint, so these steps don't run there.");
        }
        for (const Listener& l : listeners(order)) {
            const int  to = half_.keeps(l.on) ? after(l.on, l.exit) : -1;
            Inputs     in;
            bool       worked_out = i_.fed(l.on, "shouldexecute");
            const auto filter = [&](const char* name) {
                std::string port = listener_literal(name, l.event);
                if (std::string_view(name) == "actor" && !i_.fed(l.on, port) && i_.literal(l.on, port) == nullptr) port = name;
                const bool fed = i_.fed(l.on, port);
                worked_out |= fed;
                if (fed ? to >= 0 : i_.setting(l.on, port) != 0) add_input(l.on, in, port, name);
            };
            in.emplace_back("limit", int_input(static_cast<i64>(listener_limit(i_.node(l.on), l.event))));
            if (i_.setting(l.on, listener_literal("once", l.event)) != 0) in.emplace_back("once", kTrue);
            filter("actor");
            filter("component");
            if (to >= 0 && i_.fed(l.on, "shouldexecute")) add_input(l.on, in, "shouldexecute");
            std::string filters;
            for (const auto& [port, x] : in) filters += "," + json_text(port) + ":" + x;
            const u64 event = i_.setting(l.on, listener_literal("event", l.event));
            starts_.push_back({"{\"on\":\"event\",\"event\":\"" + hex16(event) + "\",\"step\":", to, filters + "}", event, worked_out});
        }
    }

    void write_functions() {
        std::vector<int> steps;
        for (std::size_t at = 0; at < functions_.size(); ++at) {
            const GraphFunction& f = i_.g.functions[functions_[at]];
            const int            step = half_.keeps(f.entry) ? after(f.entry, 0) : -1;
            if (f.full_concurrency != 0 && exit_of(f.entry, 1) && half_.keeps(*exit_of(f.entry, 1)))
                gap(f.entry, "Calls past its limit start at another step; a server can't do that yet.");
            function_rows_.push_back(function_json(f, step, f.concurrency == 0 ? 0 : function_hash(f), f.concurrency == 0 || f.aliases.empty() ? 0 : f.aliases[0]));
            steps.push_back(step);
            while (!todo_.empty()) {
                const auto [id, k] = todo_.front();
                todo_.pop_front();
                write_step(id, k);
            }
        }
        // a program's function has two names; further ones get rows of their own
        for (std::size_t at = 0; at < steps.size(); ++at) {
            const GraphFunction& f = i_.g.functions[functions_[at]];
            for (std::size_t k = 1; f.concurrency != 0 && k < f.aliases.size(); k += 2)
                function_rows_.push_back(function_json(f, steps[at], f.aliases[k], k + 1 < f.aliases.size() ? f.aliases[k + 1] : 0));
        }
    }
    Row function_json(const GraphFunction& f, int step, u64 hash, u64 alias) {
        if (f.params.size() > kMostParameters) gap(f.entry, "This function has more than 12 inputs and outputs; a server takes 12.");
        Row row{"{\"name\":" + json_text(f.name) + ",\"hash\":\"" + hex16(hash) + "\",\"alias\":\"" + hex16(alias) + "\",\"step\":", step, ",\"params\":["};
        for (std::size_t k = 0; k < f.params.size(); ++k) {
            const char* type = type_name(f.params[k].kind);
            if (type == nullptr) gap(f.entry, "One of its inputs or outputs is a part of a file; a server can't take that yet.");
            else row.after += (k ? ",\"" : "\"") + std::string(type) + "\"";
        }
        row.after += "]}";
        return row;
    }

    // As many as in the players' games, so that both drop the same events when all are busy.
    u32 threads() const { return std::min(thread_count(i_.g), kMostThreads); }

    const Index&         i_;
    const Half&          half_;
    const ServerContext& m_;
    std::string          name_ = "script";

    std::vector<std::string>                                    variables_, values_;
    std::vector<Row>                                            starts_, run_, function_rows_;   // run_: the threads another script starts
    std::unordered_map<std::string, int>                        variables_at_, values_at_;
    std::vector<int>                                            depths_;
    std::vector<std::pair<int, u32>>                            results_;   // a value that reads a call's output, the call
    std::vector<Step>                                           steps_;
    std::unordered_map<u32, int>                                steps_at_;
    std::deque<std::pair<u32, int>>                             todo_;
    std::vector<std::size_t>                                    functions_;
    std::map<std::size_t, int>                                  functions_at_;
    std::set<u64>                                               change_starts_;
    std::unordered_set<u32>                                     working_;
    std::set<u64>                                               switched_;
    bool                                                        switches_own_{}, switches_any_{};
    std::map<u64, u32>                                          walls_;
    std::set<SharedVar>                                         shared_;
    std::set<LocalVar>                                          locals_;
    std::set<AskedObject>                                       asked_parts_;
    std::map<AskedObject, u32>                                  held_;
    std::set<AskedValue>                                        asked_values_;
    std::map<u32, std::string>                                  gaps_, notes_;
};

const GraphNode* unknown_node(const NodeGraph& g, const NodeCatalog& c) {
    const auto n = std::ranges::find_if(g.nodes, [&](const GraphNode& x) { return !x.raw && c.find(x.type) == nullptr; });
    return n == g.nodes.end() ? nullptr : &*n;
}

std::size_t size_of(const ServerContext& m) {
    return m.events.size() + m.functions.size() + m.results.size() + m.asked.size() + m.own.size() + m.watched.size() + m.watched_own.size() + m.lists.size() + m.blackboard + m.every_event +
           m.every_variable + m.every_function;
}

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

}  // namespace

std::span<const ComponentValue> component_values() { return kComponentValues; }

bool is_state_step(std::string_view type) {
    return type == "TransitionStateNode" || type == "FullTransitionStateNode" || type == "PushScriptStateNode" || type == "PopScriptStateNode" || type == "CurrentStateExpression" ||
           type == "IsStateTransitioningExpression";
}

Result<std::vector<ScriptState>> script_states(const ScriptModule& m) {
    // script_state_names(stack, &names, &prefixes, &count) and script_state_components(&stacks, &count), as the game's compiler
    // writes them for no stack and for one; no module has more. -1: any byte.
    constexpr int kNone[] = {0x33, 0xC0, 0x48, 0x89, 0x01, 0x89, 0x02, 0xC3};
    constexpr int kOne[] = {0x48, 0x8D, 0x05, -1, -1, -1, -1, 0x48, 0x89, 0x01, 0xC7, 0x02, 1, 0, 0, 0, 0xC3};
    constexpr int kNames[] = {0x48, 0xB8, -1,   -1,   -1,   -1,   -1,   -1,   -1,   -1,   0x48, 0x3B, 0xC8, 0x74, 0x0C, 0x33, 0xC0, 0x48, 0x89, 0x02, 0x49, 0x89, 0x00, 0x41, 0x89, 0x01, 0xC3, 0x48,
                              0x8D, 0x05, -1,   -1,   -1,   -1,   0x48, 0x89, 0x02, 0x48, 0x8D, 0x05, -1,   -1,   -1,   -1,   0x49, 0x89, 0x00, 0x41, 0xC7, 0x01, -1,   -1,   0,    0,    0xC3};
    constexpr std::size_t kMost = 256;
    const auto            refused = [&] { return std::vector{refusal("SCR.SERVER.STATES", "The editor can't read the states of this script.", m.asset())}; };
    const auto            fits = [](std::span<const u8> code, std::span<const int> shape) {
        return code.size() >= shape.size() && std::equal(shape.begin(), shape.end(), code.begin(), [](int want, u8 is) { return want < 0 || want == is; });
    };
    const auto number = [](std::span<const u8> code, std::size_t at, std::size_t size) {
        u64 v = 0;
        for (std::size_t k = size; k-- > 0;) v = v << 8 | code[at + k];
        return v;
    };
    const auto stacks = m.function_body("script_state_components"), names = m.function_body("script_state_names");
    if (!stacks.has_value() || !names.has_value()) return refused();
    if (fits(stacks.value(), kNone)) return std::vector<ScriptState>{};
    if (!fits(stacks.value(), kOne) || !fits(names.value(), kNames)) return refused();
    // the table an instruction points at, counted from its end
    const auto table = [&](const char* function, std::span<const u8> code, std::size_t at) {
        return m.bytes_at_rva(*m.symbol_rva(function) + static_cast<u32>(at) + 4 + static_cast<u32>(number(code, at, 4))).value_or(std::span<const u8>{});
    };
    const u64  stack = number(names.value(), 2, 8);
    const auto count = static_cast<std::size_t>(number(names.value(), 50, 4));
    const auto stack_at = table("script_state_components", stacks.value(), 3);
    const auto name_at = table("script_state_names", names.value(), 30), prefix_at = table("script_state_names", names.value(), 40);
    if (count > kMost || stack_at.size() < 8 || number(stack_at, 0, 8) != stack || name_at.size() < count * 8 || prefix_at.size() < count * 8) return refused();
    std::vector<ScriptState> out;
    for (std::size_t k = 0; k < count; ++k) out.push_back({stack, number(name_at, k * 8, 8), number(prefix_at, k * 8, 8)});
    return out;
}

Result<std::set<u64>> server_request_events(const std::filesystem::path& event_roles_tsv) {
    std::ifstream in(event_roles_tsv);
    if (!in) return std::vector{refusal("SCR.SERVER.EVENT_ROLES", "The list of the game's events is missing: " + event_roles_tsv.filename().string() + ".")};
    std::set<u64> events;
    for (std::string line; std::getline(in, line);) {
        if (!line.starts_with("request\t")) continue;
        std::size_t at = line.find('\t', 8);
        if (at == std::string::npos) continue;
        std::string_view hash = std::string_view(line).substr(at + 1);
        hash = hash.substr(0, hash.find('\t'));
        if (hash.starts_with("0x")) hash.remove_prefix(2);
        u64 event = 0;
        if (std::from_chars(hash.data(), hash.data() + hash.size(), event, 16).ec == std::errc{} && event != 0) events.insert(event);
    }
    return events;
}

bool only_shows(std::string_view type) {
    return find_group(type) == Group::Show && !type.starts_with("Debug") && !type.starts_with("R15NetPlayEmote");   // an emote is sent to everyone
}

bool acts(std::string_view type) { return find_group(type) != Group::NetVars && !type.ends_with("Expression"); }

// A platform row sets its object's place each frame, and the game moves the wall of every object whose place changed.
u32 wall_use(std::string_view type, std::optional<u64> part) {
    if (type == "EnablePlatformNode") return kMovesWalls;
    if (type.starts_with("TransformSet") || type == "TransformDetachFromParentNode" || type == "TeleportNode") return kMovesWalls;
    if (type == "EnableActorNode" || type == "EnableCollisionNode") return kSwitchesWalls;
    if (type != "EnableComponentNode" && type != "EnableScriptActorComponentNode" && type != "EnablePhysicsNode") return 0;
    return !part || *part == 0 || *part == kNobody || *part == kPhysicsPart ? kSwitchesWalls : 0;
}

ServerContext server_context(std::span<const ServerScript> scripts, const NodeCatalog& c, ServerContext m) {
    struct Read {
        Index index;
        Sides sides;
        Read(const NodeGraph& g, StepTypes& types) : index(g, types), sides(index) {}
    };
    StepTypes                                          types(c);
    std::vector<std::pair<u64, std::unique_ptr<Read>>> graphs;
    for (const ServerScript& s : scripts) {
        if (s.graph == nullptr || unknown_node(*s.graph, c) != nullptr) continue;
        graphs.emplace_back(s.script, std::make_unique<Read>(*s.graph, types));
        for (const GraphFunction& f : s.graph->functions) {
            std::vector<ServerParameter> parameters;
            for (const FunctionParamDecl& p : f.params) parameters.push_back({param_hash(p), p.kind});
            m.parameters.emplace(function_hash(f), parameters);
            for (const u64 alias : f.aliases) m.parameters.emplace(alias, parameters);
        }
        if (!s.states.empty()) m.states[s.script] = s.states;
        const Index& index = graphs.back().second->index;
        for (const auto& [id, n] : index.nodes) {
            if (!n->type.starts_with("SetExternalScript")) continue;
            const auto name = index.number(id, {"name", "variablename"});
            if (name) m.set_elsewhere.insert(*name);
            else m.sets_any = true;
        }
    }
    for (std::size_t before = ~std::size_t{0}; before != size_of(m);) {
        before = size_of(m);
        for (const auto& [script, read] : graphs) Half(read->index, read->sides, m, script).teach(m);
    }
    return m;
}

Result<ServerProgram> server_program(const NodeGraph& g, const NodeCatalog& c, const ServerContext& m, u64 script) {
    if (const GraphNode* n = unknown_node(g, c))
        return std::vector{refusal("SCR.SERVER.UNKNOWN_STEP", "The script uses a step this editor doesn't know: " + n->type + ".", n->type)};
    if (g.nodes.empty()) return ServerProgram{};
    StepTypes   types(c);
    const Index index(g, types);
    const Sides sides(index);
    const Half  half(index, sides, m, script);
    Writer      writer(index, half, m);
    if (script != 0) writer.set_name(hex16(script));
    return writer.write();
}

}  // namespace echo::script
