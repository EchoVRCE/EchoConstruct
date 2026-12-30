#include <ui/object_needs.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/mode_checklist.hpp>
#include <echo/persistence/role_holders.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <unordered_map>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>
#include <ui/inspect.hpp>
#include <ui/volume_kinds.hpp>
#include <ui/volume_shapes.hpp>
#include <ui/views.hpp>
#include <ui/object_names.hpp>

namespace echo::ui::needs {
namespace {

constexpr std::string_view kHeader = "kind\tid\tcheck\tsubject\tseverity\tfix\tfix_arg\tevidence\tsentence";
constexpr std::string_view kVolumePrefix = "volume:";
constexpr std::string_view kPendingPrefix = "pending:";
constexpr std::string_view kAnyKind = "any";
constexpr u64 kNoEventValue = ~u64{0};

std::atomic<u64> g_generation{0};
u64 next_generation() { return g_generation.fetch_add(1, std::memory_order_relaxed) + 1; }

CsNameHash system_of(std::string_view type_name) {
    std::string full(type_name);
    full += "Win10";
    return static_cast<CsNameHash>(static_cast<u64>(rad_hash(full)));
}

Diagnostic data_error(std::string_view code, std::string_view file, std::size_t line, std::string message) {
    return Diagnostic{Severity::Blocking, std::string(code), std::string(file) + ":" + std::to_string(line) + ": " + std::move(message), std::string(file), std::nullopt};
}
Diagnostic need_error(std::string_view code, std::string message) {
    return Diagnostic{Severity::Blocking, std::string(code), std::move(message), {}, std::nullopt};
}

std::vector<std::string_view> split(std::string_view text, char sep) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t at = text.find(sep, start);
        out.push_back(text.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
        if (at == std::string_view::npos) return out;
        start = at + 1;
    }
}

template <class E, std::size_t N>
std::optional<E> named(std::string_view text, const std::pair<std::string_view, E> (&table)[N]) {
    for (const auto& [name, value] : table) {
        if (name == text) return value;
    }
    return std::nullopt;
}

constexpr std::pair<std::string_view, Check> kChecks[] = {
    {"component", Check::Component}, {"field-set", Check::FieldSet}, {"ref-resolves", Check::RefResolves},
    {"listener", Check::Listener}, {"owns-shape", Check::OwnsShape}, {"level-role", Check::LevelRole},
    {"script", Check::Script}, {"model", Check::Model}, {"starter-param", Check::StarterParam}, {"resource-key", Check::ResourceKey}};
constexpr std::pair<std::string_view, FixKind> kFixes[] = {
    {"none", FixKind::None}, {"add-component", FixKind::AddComponent}, {"set-default", FixKind::SetDefault},
    {"pick", FixKind::Pick}, {"place-kit", FixKind::PlaceKit}, {"attach-graph", FixKind::AttachGraph},
    {"open-panel", FixKind::OpenPanel}};
constexpr std::pair<std::string_view, Evidence> kEvidence[] = {
    {"V", Evidence::Verified}, {"R", Evidence::Read}, {"A", Evidence::Assumed}};
constexpr std::pair<std::string_view, Severity> kSeverities[] = {
    {"blocking", Severity::Blocking}, {"warning", Severity::Warning}, {"info", Severity::Info}};

struct KeyField {
    std::string       name;
    std::string       label;
    ResourceKeyReader read{};
};
std::vector<KeyField>& key_fields() {
    static std::vector<KeyField> fields;
    return fields;
}

bool valid_id(std::string_view id) {
    return !id.empty() && std::ranges::all_of(id, [](char ch) { return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.'; });
}

// `<CR type>.<field>[+<field>...]`
struct FieldSubject { std::string_view type; std::vector<std::string_view> fields; };
std::optional<FieldSubject> field_subject(std::string_view subject) {
    const std::size_t dot = subject.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 == subject.size()) return std::nullopt;
    FieldSubject out{subject.substr(0, dot), split(subject.substr(dot + 1), '+')};
    if (std::ranges::any_of(out.fields, [](std::string_view f) { return f.empty(); })) return std::nullopt;
    return out;
}

std::optional<std::string> subject_refusal(Check check, std::string_view subject) {
    switch (check) {
        case Check::Component:
            if (registry::cr_layout_for_system(system_of(subject)) == nullptr) return "no component type \"" + std::string(subject) + "\"";
            return std::nullopt;
        case Check::FieldSet:
        case Check::RefResolves:
        case Check::Listener: {
            const std::optional<FieldSubject> fs = field_subject(subject);
            if (!fs) return "the subject is <component type>.<field>, not \"" + std::string(subject) + "\"";
            const CsNameHash system = system_of(fs->type);
            if (registry::cr_layout_for_system(system) == nullptr) return "no component type \"" + std::string(fs->type) + "\"";
            if (detail::g_needs_mutant == detail::NeedsMutant::UnknownFieldAccepted) return std::nullopt;
            for (std::string_view field : fs->fields) {
                if (!model::FieldAccess::resolve(system, field).has_value()) {
                    return std::string(fs->type) + " has no field \"" + std::string(field) + "\"";
                }
            }
            return std::nullopt;
        }
        case Check::LevelRole: {
            const std::size_t colon = subject.find(':');
            u32 min = 0;
            const std::string_view count = colon == std::string_view::npos ? std::string_view{} : subject.substr(colon + 1);
            if (colon == 0 || count.empty() || std::from_chars(count.data(), count.data() + count.size(), min).ec != std::errc{}) {
                return "the subject is <role>:<minimum>, not \"" + std::string(subject) + "\"";
            }
            return std::nullopt;
        }
        case Check::StarterParam: {
            const std::optional<FieldSubject> fs = field_subject(subject);
            if (!fs) return "the subject is <starter key>.<param>[+<param>...], not \"" + std::string(subject) + "\"";
            return std::nullopt;
        }
        case Check::ResourceKey:
            if (subject.empty() || subject.find_first_of(". \t") != std::string_view::npos)
                return "the subject is the name a field registers its resource keys under, not \"" + std::string(subject) + "\"";
            return std::nullopt;
        case Check::Script:
        case Check::Model:
        case Check::OwnsShape:
            if (!subject.empty()) return "this check takes no subject";
            return std::nullopt;
    }
    return std::nullopt;
}

// One of the game's own objects, which work without what the user's need: its triggers that a script reads by name have
// no shape. One the user made or copied still needs it.
bool shipped_as_it_is(const model::Actor& actor, const NeedContext& ctx) {
    if (ctx.game_ships_like == nullptr || (!actor.name.empty() && !persistence::is_minted_name(actor.name))) return false;
    return ctx.counting || ctx.game_ships_like(actor);
}

// A trigger, checkpoint or kill volume may hold its boxes and spheres itself, as the ones made in the editor do.
// A "volume:" rule names no component, so any of the object's may hold them.
bool holds_shapes(const model::Actor& actor, const NeedRule& rule) {
    const bool any = rule.kind_name.starts_with(kVolumePrefix);
    return std::ranges::any_of(actor.components, [&](const model::ComponentInstance& c) {
        return (any || c.system == rule.kind) && std::ranges::any_of(std::array{"boxes", "spheres"}, [&](const char* shapes) {
            const Result<model::NestedTable> table = model::read_nested(c, shapes);
            return table.has_value() && !table.value().rows.empty();
        });
    });
}

const model::FieldValue* field_on(const model::Actor& actor, CsNameHash system, std::string_view field, int* component_index = nullptr) {
    const Result<model::FieldRef> ref = model::FieldAccess::resolve(system, field);
    if (!ref.has_value()) return nullptr;
    for (std::size_t i = 0; i < actor.components.size(); ++i) {
        if (actor.components[i].system != system) continue;
        if (component_index) *component_index = static_cast<int>(i);
        return model::FieldAccess::read(actor.components[i], ref.value());
    }
    return nullptr;
}

bool carries(const model::Actor& actor, CsNameHash system) {
    return std::ranges::any_of(actor.components, [&](const model::ComponentInstance& c) { return c.system == system; });
}

std::optional<u64> held_u64(const model::FieldValue* value) {
    if (value == nullptr) return std::nullopt;
    if (const auto* sym = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value->v)) return *raw;
    return std::nullopt;
}

// The field's stored width on the card; 0 when the card does not list it.
u32 card_width(CsNameHash system, std::string_view field) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) return 0;
    for (const registry::FieldSpec& spec : layout->record->fields) {
        if (spec.name == field) return spec.byte_size;
    }
    return 0;
}

// The game's "none" for an integer field is all ones at its stored width: 65535 in the 2-byte teamid ("No team"),
// ~0 in an event symbol. Zero is a real value there (team 0 is Blue).
bool value_is_set(const model::FieldValue& value, u32 width) {
    if (const auto* f = std::get_if<f32>(&value.v)) return *f > 0.0f;
    if (const std::optional<u64> raw = held_u64(&value)) return *raw != 0 && *raw != kNoEventValue;
    const auto* u = std::get_if<u32>(&value.v);
    if (u == nullptr || width == 0 || width > 4 || detail::g_needs_mutant == detail::NeedsMutant::NoneValueSet) return true;
    const u32 none = width == 4 ? ~u32{0} : (u32{1} << (8 * width)) - 1;
    return *u != none;
}

// A census row's fix_arg is the component's type name as the cards spell it.
CsNameHash component_system(std::string_view type_name) {
    const auto exact = static_cast<CsNameHash>(static_cast<u64>(rad_hash(std::string(type_name))));
    return registry::cr_layout_for_system(exact) != nullptr ? exact : system_of(type_name);
}

std::string id_token(std::string_view name) {
    std::string token;
    for (char ch : name) token += (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ? ch : '_');
    return token;
}

// The families whose findings already say what an object lacks; a need covered by one is shown through it.
bool folded_family(std::string_view code) {
    constexpr std::string_view kPrefixes[] = {"VAL.SPAWN.", "MODE.REQ."};
    constexpr std::string_view kCodes[] = {"VAL.SIBLINGS.MISSING", "VAL.COMPONENT.NEEDED", "PRE.OBJECT.MISSING_COMPONENT"};
    for (std::string_view p : kPrefixes) {
        if (code.starts_with(p)) return true;
    }
    return std::ranges::find(kCodes, code) != std::end(kCodes);
}

// A built-in finding covers a need when they are about the same lack: missing components for component checks,
// spawn and mode findings for level roles.
bool covers(std::string_view code, Check check) {
    if (check == Check::Component) return code == "VAL.SIBLINGS.MISSING" || code == "VAL.COMPONENT.NEEDED" || code == "PRE.OBJECT.MISSING_COMPONENT";
    if (check == Check::LevelRole) return code.starts_with("VAL.SPAWN.") || code.starts_with("MODE.REQ.");
    return false;
}

// FWR-40, FWR-49: the kind the GUI shows. A record with several candidate kinds is no kind, so no kind's needs apply.
std::optional<std::string> volume_kind(const model::Document& doc, const model::Actor& actor) {
    std::optional<volumes::PlacedKind> placed = volumes::volume_kind_of(doc, actor);
    if (!placed || placed->key.empty() || !placed->candidates.empty()) return std::nullopt;
    return std::move(placed->key);
}

std::string_view id_family(std::string_view id) { return id.substr(0, id.find('.')); }

// The level's role holders, counted once: the largest count any kit's selectors give each role.
struct RoleTally {
    std::string why_unknown;   // set when the checklist is missing
    std::vector<std::pair<std::string, std::size_t>> held;
};

RoleTally tally_roles(const NeedContext& ctx) {
    RoleTally t;
    if (ctx.checklist == nullptr) {
        t.why_unknown = "the mode checklist did not load (data/modes/requirements.tsv or a recipe in data/kits/recipes); "
                        "fix the MODE.DATA error it printed at start and reopen the level";
        return t;
    }
    std::vector<std::string_view> kits;
    for (const persist::RoleSelector& s : ctx.checklist->roles) {
        if (std::ranges::find(kits, std::string_view(s.kit)) == kits.end()) kits.push_back(s.kit);
    }
    const std::span<const kits::CarriedSourceRow> carried =
        detail::g_needs_mutant == detail::NeedsMutant::CarriedIgnored ? std::span<const kits::CarriedSourceRow>{} : ctx.carried;
    for (std::vector<persist::RoleCount>& of_kit : persist::held_roles(*ctx.checklist, kits, ctx.doc, carried)) {
        for (persist::RoleCount& count : of_kit) {
            auto it = std::ranges::find(t.held, count.role, &std::pair<std::string, std::size_t>::first);
            if (it == t.held.end()) t.held.emplace_back(std::move(count.role), count.holders.size());
            else it->second = std::max(it->second, count.holders.size());
        }
    }
    return t;
}

// A move changes no holder, so the tally of the last content is kept.
std::shared_ptr<const RoleTally> kept_tally(const NeedContext& ctx) {
    if (!ctx.content) return std::make_shared<const RoleTally>(tally_roles(ctx));
    static std::mutex                       mutex;
    static std::optional<ContentStamp>      stamp;
    static const persist::ModeChecklist*    checklist = nullptr;
    static std::shared_ptr<const RoleTally> tally;
    std::lock_guard lock(mutex);
    if (tally == nullptr || stamp != ctx.content || checklist != ctx.checklist) {
        tally = std::make_shared<const RoleTally>(tally_roles(ctx));
        stamp = ctx.content;
        checklist = ctx.checklist;
    }
    return tally;
}

struct RoleSubject {
    std::string_view role;
    u32              min{};
};

RoleSubject role_subject(std::string_view subject) {
    const std::size_t colon = subject.find(':');
    RoleSubject s{subject.substr(0, colon), 1};
    if (colon != std::string_view::npos) std::from_chars(subject.data() + colon + 1, subject.data() + subject.size(), s.min);
    return s;
}

struct StarterSubject {
    std::string_view key;
    std::vector<std::string_view> params;
};

StarterSubject starter_subject(std::string_view subject) {
    const std::size_t dot = subject.find('.');
    return {subject.substr(0, dot), dot == std::string_view::npos ? std::vector<std::string_view>{} : split(subject.substr(dot + 1), '+')};
}

std::string_view origin_graph(const model::Document& doc, const model::Actor& actor) {
    const u64 key = static_cast<u64>(actor.nodeid);
    const auto first = std::ranges::lower_bound(doc.feature_origins, std::pair{model::FeatureOrigin::Subject::Actor, key}, {},
                                                [](const model::FeatureOrigin& o) { return std::pair{o.subject, o.key}; });
    for (auto it = first; it != doc.feature_origins.end() && it->subject == model::FeatureOrigin::Subject::Actor && it->key == key; ++it) {
        if (!it->graph.empty()) return it->graph;
    }
    return {};
}

const script::GraphNode* node_of(const script::AuthoredGraph& graph, u32 id) {
    const auto it = std::ranges::find(graph.nodes, id, &script::GraphNode::id);
    return it == graph.nodes.end() ? nullptr : &*it;
}

NeedResult check_one(const NeedRule& rule, const NeedContext& ctx, const model::Actor& actor, const RoleTally* roles) {
    NeedResult r{&rule, NeedState::Unknown, {}, {}};
    auto met = [&] { r.state = NeedState::Met; };
    auto unmet = [&](std::string why) { r.state = NeedState::Unmet; r.detail = std::move(why); };
    switch (rule.check) {
        case Check::Component: {
            const CsNameHash system = rule.census ? component_system(rule.fix_arg) : system_of(rule.subject);
            if (carries(actor, system) || (rule.census && ctx.game_ships_like != nullptr && ctx.game_ships_like(actor))) met();
            else unmet("it has no " + rule.subject + " component");
            break;
        }
        case Check::FieldSet: {
            const FieldSubject fs = *field_subject(rule.subject);
            const CsNameHash system = system_of(fs.type);
            for (std::string_view field : fs.fields) {
                const model::FieldValue* value = field_on(actor, system, field);
                if (value == nullptr || !value_is_set(*value, card_width(system, field))) {
                    unmet("its " + std::string(field) + " is not set");
                    return r;
                }
            }
            met();
            break;
        }
        case Check::RefResolves: {
            const FieldSubject fs = *field_subject(rule.subject);
            const std::optional<u64> target = held_u64(field_on(actor, system_of(fs.type), fs.fields.front()));
            if (!target || *target == 0 || *target == kNoEventValue) unmet("its " + std::string(fs.fields.front()) + " names no object");
            else if (model::find_actor_by_nodeid(ctx.doc, static_cast<ActorNameHash>(*target)) == nullptr)
                unmet("the object its " + std::string(fs.fields.front()) + " named is no longer in the level");
            else met();
            break;
        }
        case Check::ResourceKey: {
            const auto named_here = [&](const KeyField& f) { return f.name == rule.subject; };
            const std::ptrdiff_t readers = std::ranges::count_if(key_fields(), named_here);
            if (readers != 1) {
                r.detail = readers == 0 ? "nothing in this editor reads keys from \"" + rule.subject + "\", so they cannot be checked"
                                        : "two parts of this editor read keys from \"" + rule.subject + "\", so neither answer is trusted";
                break;
            }
            const KeyField& field = *std::ranges::find_if(key_fields(), named_here);
            const HeldKeys held = field.read(ctx, actor);
            if (!held.unknown.empty()) {
                r.detail = held.unknown;
                break;
            }
            const auto map_holds = [&](u64 key) {
                return std::ranges::any_of(ctx.doc.resources, [&](const model::Resource& res) { return static_cast<u64>(res.name) == key; });
            };
            const std::size_t missing = static_cast<std::size_t>(std::ranges::count_if(held.keys, [&](const HeldKey& k) {
                return k.owner == KeyOwner::Map && !map_holds(k.key);
            }));
            if (missing == 0) met();
            else if (missing == 1) unmet("one of its " + field.label + " names something that is neither the game's nor kept in this map");
            else unmet(std::to_string(missing) + " of its " + field.label + " name something that is neither the game's nor kept in this map");
            break;
        }
        case Check::Listener: {
            if (ctx.session.events == nullptr) {
                r.detail = "the level's scripts are not read yet, so nobody can tell what listens to its events; reopen the level, "
                           "then press Check again in Problems";
                break;
            }
            const FieldSubject fs = *field_subject(rule.subject);
            const CsNameHash system = system_of(fs.type);
            bool sends = false, own_event = false;
            for (std::string_view field : fs.fields) {
                const std::optional<u64> event = held_u64(field_on(actor, system, field));
                if (!event || *event == 0 || *event == kNoEventValue) continue;
                sends = true;
                const script::EventRef* ref = ctx.session.events->find(*event);
                own_event |= ref != nullptr && ref->map_scoped;
                const bool graph_blind = detail::g_needs_mutant == detail::NeedsMutant::GraphListenerIgnored;
                const bool heard = ref != nullptr && (ref->stock || std::ranges::any_of(ref->listeners, [&](const script::EventListener& l) {
                    return !graph_blind || l.node == 0;   // a graph listener carries its node id, an event table one 0
                }));
                if (heard && detail::g_needs_mutant != detail::NeedsMutant::ListenerIgnored) {
                    met();
                    return r;
                }
            }
            // The game ships buttons that send nothing and triggers nothing hears. An event the user made needs a listener.
            if (detail::g_needs_mutant == detail::NeedsMutant::ListenerIgnored || (!own_event && shipped_as_it_is(actor, ctx))) met();
            else unmet(sends ? "nothing listens to the event it sends" : "it sends no event");
            break;
        }
        case Check::OwnsShape: {
            thread_local std::vector<OwnedShape> shapes;
            owned_volume_shapes(actor, shapes);
            if (!shapes.empty() || holds_shapes(actor, rule) || shipped_as_it_is(actor, ctx)) met();
            else unmet("it has no volume shape, so nothing can enter it");
            break;
        }
        case Check::Model: {
            static const CsNameHash kModel = system_of("CInstanceModelCR");
            static const CsNameHash kStatic = system_of("CStaticInstanceModelCR");
            if (carries(actor, kModel) || carries(actor, kStatic)) met();
            else unmet("it has no model");
            break;
        }
        case Check::Script: {
            // A zone's script runs on the object that owns the map's scripts; the zone's record names it.
            if (rule.kind_name.starts_with(kVolumePrefix)) {
                const std::string_view graph = origin_graph(ctx.doc, actor);
                if (ctx.session.graphs != nullptr && !graph.empty() && ctx.session.graphs->get(graph) != nullptr) met();
                else unmet("its script was deleted");
                break;
            }
            const Result<CsNameHash> script = script::script_component_system();
            if (!script.has_value()) r.detail = "the cards have no CScriptCR type, so scripts cannot be read; reload the cards from the game folder in Settings";
            else if (carries(actor, script.value())) met();
            else unmet("it runs no script; give it one under Script in Details" + (rule.fix_arg.empty() ? std::string() : " (starter " + rule.fix_arg + ")"));
            break;
        }
        case Check::LevelRole: {
            RoleTally own;
            if (roles == nullptr) {
                own = tally_roles(ctx);
                roles = &own;
            }
            const RoleSubject want = role_subject(rule.subject);
            if (!roles->why_unknown.empty()) {
                r.detail = roles->why_unknown;
                break;
            }
            const auto it = std::ranges::find(roles->held, want.role, [](const auto& p) { return std::string_view(p.first); });
            if (it == roles->held.end()) {
                r.detail = "the mode checklist counts no \"" + std::string(want.role) + "\" role; add a role row for it to a recipe in data/kits/recipes";
            } else if (it->second >= want.min) {
                met();
            } else {
                unmet("the level has " + std::to_string(it->second) + " " + std::string(want.role) + ", it needs " + std::to_string(want.min));
            }
            break;
        }
        case Check::StarterParam: {
            const StarterSubject want = starter_subject(rule.subject);
            const script::Starter* starter = ctx.starters != nullptr ? ctx.starters->find(want.key) : nullptr;
            if (starter == nullptr) {
                r.detail = ctx.starters == nullptr ? "the script starters (data/scripts/starters.tsv) did not load; fix the error the Log in Help shows"
                                                   : "no starter \"" + std::string(want.key) + "\" in data/scripts/starters.tsv; fix this row's subject";
                break;
            }
            const std::string_view graph_name = origin_graph(ctx.doc, actor);
            const std::shared_ptr<const script::AuthoredGraph> graph =
                graph_name.empty() || ctx.session.graphs == nullptr ? nullptr : ctx.session.graphs->get(graph_name);
            if (graph == nullptr) {
                r.detail = graph_name.empty() ? "it has no script from the " + starter->title + " starter; place it again from Library > Gameplay"
                                              : "its script " + std::string(graph_name) + " was deleted; place it again from Library > Gameplay";
                break;
            }
            for (std::string_view param_name : want.params) {
                const auto param = std::ranges::find(starter->params, param_name, [](const script::StarterParam& p) { return std::string_view(p.name); });
                if (param == starter->params.end()) {
                    r.detail = "the " + starter->title + " starter has no setting \"" + std::string(param_name) + "\"; fix this row's subject";
                    return r;
                }
                for (const script::StarterTarget& target : param->targets) {
                    const script::GraphNode* placed = node_of(*graph, target.node);
                    if (placed == nullptr) {
                        r.detail = "its script " + std::string(graph_name) + " was changed by hand: the node that held " + param->name +
                                   " is gone; set it on the Script page, or place the zone again";
                        return r;
                    }
                    const auto value = placed->literals.find(target.port);
                    if (value == placed->literals.end()) {
                        unmet("its " + param->name + " is not set");
                        return r;
                    }
                    if (param->fallback) continue;
                    const script::GraphNode* original = node_of(starter->graph, target.node);
                    const auto placeholder = original != nullptr ? original->literals.find(target.port) : decltype(value){};
                    if (original != nullptr && placeholder != original->literals.end() && placeholder->second == value->second) {
                        unmet("its " + param->name + " is still the starter's placeholder");
                        return r;
                    }
                }
            }
            met();
            break;
        }
    }
    return r;
}

// An Assumed row is evaluated like any other, but stays Unknown and never blocks: the game has not confirmed it.
NeedResult judge(const NeedRule& rule, const NeedContext& ctx, const model::Actor& actor, const RoleTally* roles) {
    NeedResult r = check_one(rule, ctx, actor, roles);
    if (rule.evidence != Evidence::Assumed) return r;
    const char* seen = r.state == NeedState::Met ? "it looks met" : r.state == NeedState::Unmet ? r.detail.c_str() : "";
    std::string detail = "not yet confirmed in the game, so it never blocks";
    if (*seen != '\0') (detail += ": ") += seen;
    else if (!r.detail.empty()) (detail += "; ") += r.detail;
    r.state = NeedState::Unknown;
    r.detail = std::move(detail);
    return r;
}

std::string object_label(const model::Actor& actor, const NameTable* names) {
    return names != nullptr ? actor_label_of(actor, *names).text : shown_object_name(actor);
}

}  // namespace

NeedsRegistry::NeedsRegistry(NeedsRegistry&&) noexcept = default;
NeedsRegistry& NeedsRegistry::operator=(NeedsRegistry&&) noexcept = default;

Result<NeedsRegistry> NeedsRegistry::parse(std::span<const std::pair<std::string, std::string>> files) {
    NeedsRegistry reg;
    std::vector<Diagnostic> errors;
    std::vector<std::pair<std::string, std::string>> seen;   // (id, where)
    for (const auto& [file, text] : files) {
        std::size_t line_no = 0;
        bool header = false;
        for (std::string_view line : split(text, '\n')) {
            ++line_no;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty() || line.front() == '#') continue;
            if (!header) {
                if (line != kHeader) errors.push_back(data_error("NEEDS.DATA.HEADER", file, line_no, "the first row must be the header: " + std::string(kHeader)));
                header = true;
                continue;
            }
            const std::vector<std::string_view> cols = split(line, '\t');
            if (cols.size() != 9) {
                errors.push_back(data_error("NEEDS.DATA.COLUMNS", file, line_no, "a row has 9 tab-separated columns, this one has " + std::to_string(cols.size())));
                continue;
            }
            auto rule = std::make_unique<NeedRule>();
            rule->kind_name = std::string(cols[0]);
            rule->id = std::string(cols[1]);
            rule->subject = std::string(cols[3]);
            rule->fix_arg = std::string(cols[6]);
            rule->sentence = std::string(cols[8]);
            const std::optional<Check> check = named(cols[2], kChecks);
            const std::optional<Severity> severity = named(cols[4], kSeverities);
            const std::optional<FixKind> fix = named(cols[5], kFixes);
            const std::optional<Evidence> evidence = named(cols[7], kEvidence);
            if (!valid_id(rule->id)) { errors.push_back(data_error("NEEDS.DATA.ID", file, line_no, "the id \"" + rule->id + "\" is not [A-Z0-9_.]+")); continue; }
            if (!check) { errors.push_back(data_error("NEEDS.DATA.CHECK", file, line_no, "unknown check \"" + std::string(cols[2]) + "\"")); continue; }
            if (!severity) { errors.push_back(data_error("NEEDS.DATA.SEVERITY", file, line_no, "severity is blocking, warning or info")); continue; }
            if (!fix) { errors.push_back(data_error("NEEDS.DATA.FIX", file, line_no, "unknown fix \"" + std::string(cols[5]) + "\"")); continue; }
            if (!evidence) { errors.push_back(data_error("NEEDS.DATA.EVIDENCE", file, line_no, "evidence is V, R or A")); continue; }
            if (rule->sentence.empty()) { errors.push_back(data_error("NEEDS.DATA.SENTENCE", file, line_no, "the sentence is empty")); continue; }
            rule->check = *check;
            rule->fix = *fix;
            rule->evidence = *evidence;
            rule->severity = *evidence == Evidence::Read && *severity == Severity::Blocking ? Severity::Warning : *severity;
            if (rule->kind_name.starts_with(kPendingPrefix)) {
                if (rule->kind_name.size() == kPendingPrefix.size()) { errors.push_back(data_error("NEEDS.DATA.KIND", file, line_no, "pending: does not say why no object is bound yet")); continue; }
            } else if (rule->kind_name.starts_with(kVolumePrefix)) {
                if (rule->kind_name.size() == kVolumePrefix.size()) { errors.push_back(data_error("NEEDS.DATA.KIND", file, line_no, "volume: names no volume kind")); continue; }
            } else if (rule->kind_name == kAnyKind) {
                if (*check != Check::ResourceKey) { errors.push_back(data_error("NEEDS.DATA.KIND", file, line_no, "kind any is for resource-key rows only")); continue; }
            } else {
                rule->kind = system_of(rule->kind_name);
                if (registry::cr_layout_for_system(rule->kind) == nullptr) { errors.push_back(data_error("NEEDS.DATA.KIND", file, line_no, "no component type \"" + rule->kind_name + "\"")); continue; }
            }
            if (const std::optional<std::string> why = subject_refusal(rule->check, rule->subject)) {
                errors.push_back(data_error("NEEDS.DATA.SUBJECT", file, line_no, *why));
                continue;
            }
            const std::string where = file + ":" + std::to_string(line_no);
            if (const auto dup = std::ranges::find(seen, rule->id, &std::pair<std::string, std::string>::first); dup != seen.end()) {
                errors.push_back(data_error("NEEDS.DATA.DUPLICATE", file, line_no, "the id " + rule->id + " is already used at " + dup->second));
                continue;
            }
            seen.emplace_back(rule->id, where);
            reg.file_rules_.push_back(std::move(rule));
        }
        if (!header) errors.push_back(data_error("NEEDS.DATA.HEADER", file, 1, "the file has no header row"));
    }
    if (!errors.empty()) return Result<NeedsRegistry>(std::move(errors));
    reg.rebuild_index();
    reg.generation_ = next_generation();
    return reg;
}

Result<NeedsRegistry> NeedsRegistry::load(const std::filesystem::path& data_dir) {
    const std::filesystem::path objects = data_dir / "objects";
    std::vector<std::filesystem::path> paths{objects / "needs.tsv"};
    std::error_code ec;
    if (std::filesystem::is_directory(objects / "needs.d", ec)) {
        std::vector<std::filesystem::path> fragments;
        for (const auto& entry : std::filesystem::directory_iterator(objects / "needs.d", ec)) {
            if (entry.path().extension() == ".tsv") fragments.push_back(entry.path());
        }
        std::ranges::sort(fragments);
        paths.insert(paths.end(), fragments.begin(), fragments.end());
    }
    std::vector<std::pair<std::string, std::string>> files;
    for (const std::filesystem::path& path : paths) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            return Result<NeedsRegistry>(std::vector<Diagnostic>{need_error("NEEDS.DATA.MISSING", "The object needs table " + echo::path_utf8(path.filename()) + " cannot be read")});
        }
        std::ostringstream text;
        text << in.rdbuf();
        files.emplace_back(echo::path_utf8(path.filename()), text.str());
    }
    return parse(files);
}

void NeedsRegistry::set_census(const NeedsCensus& census) {
    census_rules_.clear();
    for (const KindRequired& kind : census.kinds) {
        for (const auto& [system, name] : kind.components) {
            if (system == kind.kind) continue;
            auto rule = std::make_unique<NeedRule>();
            const bool hashed = detail::g_needs_mutant == detail::NeedsMutant::CensusHashId;
            rule->id = "CENSUS." + (hashed ? std::to_string(static_cast<u64>(kind.kind)) : id_token(kind.kind_name)) + "." + id_token(name);
            rule->kind = kind.kind;
            rule->kind_name = kind.kind_name;
            rule->check = Check::Component;
            rule->subject = name;
            rule->fix = FixKind::AddComponent;
            const registry::CrLayout* layout = registry::cr_layout_for_system(system);
            rule->fix_arg = layout != nullptr ? std::string(layout->type_name) : name;
            rule->sentence = "It's missing a part it needs to work. Fix adds it.";
            rule->census = true;
            census_rules_.push_back(std::move(rule));
        }
    }
    priority_ = census.priority;
    census_ready_ = true;
    rebuild_index();
    generation_ = next_generation();
}

void NeedsRegistry::rebuild_index() {
    all_.clear();
    by_kind_.clear();
    by_volume_.clear();
    auto add = [&](const NeedRule* rule) {
        all_.push_back(rule);
        if (rule->kind_name.starts_with(kPendingPrefix)) return;
        if (rule->kind_name.starts_with(kVolumePrefix)) {
            const std::string key = rule->kind_name.substr(kVolumePrefix.size());
            auto it = std::ranges::find(by_volume_, key, &decltype(by_volume_)::value_type::first);
            if (it == by_volume_.end()) by_volume_.push_back({key, {rule}});
            else it->second.push_back(rule);
        } else {
            auto it = std::ranges::find(by_kind_, rule->kind, &decltype(by_kind_)::value_type::first);
            if (it == by_kind_.end()) by_kind_.push_back({rule->kind, {rule}});
            else it->second.push_back(rule);
        }
    };
    for (const auto& rule : file_rules_) add(rule.get());
    for (const auto& rule : census_rules_) add(rule.get());
    std::ranges::sort(by_kind_, {}, &decltype(by_kind_)::value_type::first);
    std::ranges::sort(by_volume_, {}, &decltype(by_volume_)::value_type::first);
}

std::span<const NeedRule* const> NeedsRegistry::rules_for(CsNameHash kind) const {
    const auto it = std::ranges::lower_bound(by_kind_, kind, {}, &decltype(by_kind_)::value_type::first);
    return it != by_kind_.end() && it->first == kind ? std::span<const NeedRule* const>(it->second) : std::span<const NeedRule* const>{};
}

std::span<const NeedRule* const> NeedsRegistry::rules_for_volume(std::string_view volume_kind) const {
    const auto it = std::ranges::lower_bound(by_volume_, volume_kind, {}, [](const auto& row) { return std::string_view(row.first); });
    return it != by_volume_.end() && it->first == volume_kind ? std::span<const NeedRule* const>(it->second) : std::span<const NeedRule* const>{};
}

// Must-fail needs-realloc: the key moves on every read, so the Problems cache re-runs the producer on an unchanged level.
u64 NeedsRegistry::generation() const noexcept {
    return detail::g_needs_mutant == detail::NeedsMutant::Realloc ? next_generation() : generation_;
}

const NeedRule* NeedsRegistry::find(std::string_view id) const {
    const auto it = std::ranges::find_if(all_, [&](const NeedRule* r) { return r->id == id; });
    return it != all_.end() ? *it : nullptr;
}

std::string finding_code(const NeedRule& rule) { return "OBJ.NEED." + rule.id; }

ResourceKeyFieldRegistration::ResourceKeyFieldRegistration(std::string_view name, std::string_view label, ResourceKeyReader read) {
    key_fields().push_back({std::string(name), std::string(label), read});
}

bool auto_fixable(FixKind fix) noexcept {
    if (fix == FixKind::Pick) return detail::g_needs_mutant == detail::NeedsMutant::PickAutoFixed;
    return fix == FixKind::AddComponent || fix == FixKind::SetDefault || fix == FixKind::PlaceKit;
}

namespace {

std::vector<NeedResult> evaluate_with(const NeedsRegistry& reg, const NeedContext& ctx, const model::Actor& actor, const RoleTally* roles) {
    std::vector<NeedResult> out;
    const std::optional<std::string> volume = volume_kind(ctx.doc, actor);
    const std::span<const NeedRule* const> volume_rules = volume ? reg.rules_for_volume(*volume) : std::span<const NeedRule* const>{};
    for (const NeedRule* rule : volume_rules) out.push_back(judge(*rule, ctx, actor, roles));
    auto overridden = [&](const NeedRule& rule) {
        return std::ranges::any_of(volume_rules, [&](const NeedRule* v) { return id_family(v->id) == id_family(rule.id); });
    };
    // Primary kind first (the census's priority order), then every other kind the actor carries.
    std::vector<CsNameHash> kinds;
    for (CsNameHash k : reg.priority()) {
        if (carries(actor, k)) { kinds.push_back(k); break; }
    }
    for (const model::ComponentInstance& comp : actor.components) {
        if (std::ranges::find(kinds, comp.system) == kinds.end() && !reg.rules_for(comp.system).empty()) kinds.push_back(comp.system);
    }
    for (CsNameHash k : kinds) {
        for (const NeedRule* rule : reg.rules_for(k)) {
            if (!overridden(*rule)) out.push_back(judge(*rule, ctx, actor, roles));
        }
    }
    // Kind `any` rules index under kind 0, which no component system is.
    for (const NeedRule* rule : reg.rules_for(CsNameHash{})) {
        if (!overridden(*rule)) out.push_back(judge(*rule, ctx, actor, roles));
    }
    if (ctx.by_actor != nullptr) {
        const std::span<const u32> mine = ctx.by_actor->of(actor.id);
        for (NeedResult& r : out) {
            for (u32 index : mine) {
                const std::string& code = ctx.existing[index].code;
                if (folded_family(code) && covers(code, r.rule->check)) r.existing_codes.push_back(code);
            }
        }
    }
    return out;
}

bool level_has_scripts(const NeedContext& ctx) {
    if (ctx.session.graphs != nullptr && !ctx.session.graphs->names().empty()) return true;
    const Result<CsNameHash> script = script::script_component_system();
    return script.has_value() && std::ranges::any_of(ctx.doc.actors, [&](const model::Actor& a) { return carries(a, script.value()); });
}

// FWR-37: a pending row shows only where its check could apply; a check that reads scripts needs a level with scripts.
bool pending_applies(const NeedRule& rule, bool has_scripts) {
    if (detail::g_needs_mutant == detail::NeedsMutant::InfoEverywhere) return true;
    return (rule.check != Check::StarterParam && rule.check != Check::Script) || has_scripts;
}

PreflightFinding counting_line() {
    PreflightFinding f;
    f.severity = Severity::Info;
    f.code = "OBJ.NEED.COUNTING";
    f.message = "Counting the game's objects...";
    f.details.push_back("The components every stock object of a kind carries are checked on this level when the count "
                        "finishes. The count reads the game folder set in Settings.");
    return f;
}

std::string pick_label(std::string_view fix_arg) {
    if (fix_arg == "point") return "place";
    return std::string(fix_arg);   // team, sound, object
}

struct UnmetRow {
    const NeedRule*     rule;
    const model::Actor* actor;
    PreflightFinding    finding;
};

// A Warning need unmet on several objects (a stock level's triggers) is one row per need for reading (FWR-37). It
// names every object with its detail and lists every id, so nothing unmet is hidden and its fix reaches them all.
void fold_by_need(std::vector<UnmetRow>& rows, const NameTable* names, std::vector<PreflightFinding>& out) {
    std::unordered_map<const NeedRule*, std::size_t> count;
    for (const UnmetRow& row : rows) count[row.rule] += row.finding.severity == Severity::Warning;
    std::unordered_map<const NeedRule*, std::size_t> slot;
    for (UnmetRow& row : rows) {
        const std::size_t n = count[row.rule];
        if (n < 2) {
            out.push_back(std::move(row.finding));
            continue;
        }
        std::string line = object_label(*row.actor, names) + ": " + row.finding.details.front();
        const auto [at, first] = slot.try_emplace(row.rule, out.size());
        if (first) {
            PreflightFinding folded = std::move(row.finding);
            folded.message = object_label(*row.actor, names) + " and " + std::to_string(n - 1) + " more: " + row.rule->sentence;
            folded.details.clear();
            folded.actors.clear();
            out.push_back(std::move(folded));
        }
        PreflightFinding& folded = out[at->second];
        if (detail::g_needs_mutant == detail::NeedsMutant::FoldHides && !folded.actors.empty()) continue;
        folded.details.push_back(std::move(line));
        folded.actors.push_back(row.actor->id);
    }
}

}  // namespace

std::vector<NeedResult> evaluate(const NeedsRegistry& reg, const NeedContext& ctx, const model::Actor& actor) {
    return evaluate_with(reg, ctx, actor, nullptr);
}

std::vector<CsNameHash> missing_parts(const NeedsRegistry& reg, const model::Actor& actor) {
    std::vector<CsNameHash> out;
    for (const model::ComponentInstance& part : actor.components) {
        for (const NeedRule* rule : reg.rules_for(part.system)) {
            if (!rule->census) continue;
            const CsNameHash system = component_system(rule->fix_arg);
            if (!carries(actor, system) && std::ranges::find(out, system) == out.end()) out.push_back(system);
        }
    }
    return out;
}

namespace {

struct LevelRun {
    std::shared_ptr<const RoleTally> roles;   // null: not begun
    std::size_t                      next{};  // the actor to look at
    std::vector<UnmetRow>            unmet;
};

void pending_findings(const NeedsRegistry& reg, const NeedContext& ctx, std::vector<PreflightFinding>& out) {
    const bool has_scripts = level_has_scripts(ctx);
    for (const NeedRule* rule : reg.all()) {
        if (!rule->kind_name.starts_with(kPendingPrefix) || !pending_applies(*rule, has_scripts)) continue;
        PreflightFinding f;
        f.severity = Severity::Info;
        f.code = finding_code(*rule);
        f.message = "Not checked yet: " + rule->sentence;
        f.details.push_back(rule->kind_name.substr(kPendingPrefix.size()));
        out.push_back(std::move(f));
    }
    if (!reg.census_ready() && detail::g_needs_mutant != detail::NeedsMutant::NoCountingLine) out.push_back(counting_line());
}

}  // namespace

void level_findings(const NeedsRegistry& reg, const NeedContext& ctx, std::vector<PreflightFinding>& out, ProducerPieces* pieces) {
    ProducerContext blind = ctx.session;
    blind.events = nullptr;
    const NeedContext disagreeing{ctx.doc, blind, ctx.existing, ctx.by_actor, ctx.checklist, ctx.carried, ctx.starters, ctx.names, ctx.counting, ctx.game_ships_like};
    const NeedContext& use = detail::g_needs_mutant == detail::NeedsMutant::Disagree ? disagreeing : ctx;
    LevelRun whole;
    if (pieces != nullptr && pieces->kept == nullptr) pieces->kept = std::make_shared<LevelRun>();
    LevelRun& run = pieces != nullptr ? *static_cast<LevelRun*>(pieces->kept.get()) : whole;
    const auto stop_here = [&] {
        return pieces != nullptr && (pieces->more = std::chrono::steady_clock::now() >= pieces->until);
    };
    if (run.roles == nullptr) {
        run.roles = kept_tally(ctx);
        pending_findings(reg, ctx, out);
    }
    std::vector<UnmetRow>& unmet = run.unmet;
    for (; run.next < ctx.doc.actors.size(); ++run.next) {
        if (run.next % 16 == 0 && stop_here()) return;
        const model::Actor& actor = ctx.doc.actors[run.next];
        for (const NeedResult& r : evaluate_with(reg, use, actor, run.roles.get())) {
            if (r.state != NeedState::Unmet) continue;
            if (!r.existing_codes.empty() && detail::g_needs_mutant != detail::NeedsMutant::DuplicateCode) continue;
            PreflightFinding f;
            f.severity = r.rule->severity;
            f.code = finding_code(*r.rule);
            f.message = object_label(actor, ctx.names) + ": " + r.rule->sentence;
            f.details.push_back(r.detail);
            f.actors.push_back(actor.id);
            if (auto_fixable(r.rule->fix)) f.fix = PreflightFix::NeedFix;
            else if (r.rule->fix == FixKind::Pick) {
                f.fix = PreflightFix::NeedPick;
                f.fix_label = r.rule->check == Check::Listener ? "Pick what should happen" : "Pick the " + pick_label(r.rule->fix_arg);
            }
            if (r.rule->fix == FixKind::OpenPanel) f.go_to = r.rule->fix_arg;
            unmet.push_back({r.rule, &actor, std::move(f)});
        }
    }
    fold_by_need(unmet, ctx.names, out);
}

namespace {

Status refused(std::string code, std::string message) {
    Status s;
    s.add(need_error(code, std::move(message)));
    return s;
}

template <class T>
std::optional<T> number_in(std::string_view text) {
    T value{};
    const char* const end = text.data() + text.size();
    const auto [stop, ec] = std::from_chars(text.data(), end, value);
    if (text.empty() || ec != std::errc{} || stop != end) return std::nullopt;
    return value;
}

// The names the Inspector gives the field's values ("Blue", "Orange", "No team"); empty when it names none.
std::span<const inspect::EnumItem> named_items(CsNameHash system, std::string_view field) {
    const inspect::ComponentEditor* editor = inspect::editor_for(system);
    if (editor == nullptr) return {};
    for (const inspect::FieldSpec& spec : editor->fields) {
        if (spec.field == field) return spec.items;
    }
    return {};
}

bool same_letters(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}

std::string item_names(std::span<const inspect::EnumItem> items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += i + 1 == items.size() ? " or " : ", ";
        out += items[i].label;
    }
    return out;
}

// `text` as the field's next value: a number, one of the Inspector's names for it, an event or sound name, or
// "actor:<nodeid>". nullopt, with `why` in real words, when it is none of those.
std::optional<model::FieldValue> value_from_text(const model::Document& doc, model::FieldValue value, CsNameHash system,
                                                 std::string_view field, std::string_view text, std::string& why) {
    const bool unchecked = detail::g_needs_mutant == detail::NeedsMutant::ValueUnchecked;
    const std::string quoted = "\"" + std::string(text) + "\"";
    if (auto* f = std::get_if<f32>(&value.v)) {
        const std::optional<f32> n = number_in<f32>(text);
        if (!n && !unchecked) {
            why = quoted + " is not a number; give its " + std::string(field) + " as one, such as 100";
            return std::nullopt;
        }
        *f = n.value_or(0.0f);
        return value;
    }
    if (auto* u = std::get_if<u32>(&value.v)) {
        const std::span<const inspect::EnumItem> items = named_items(system, field);
        const auto item = std::ranges::find_if(items, [&](const inspect::EnumItem& i) { return same_letters(i.label, text); });
        const std::optional<u32> n = item != items.end() ? std::optional<u32>(item->value) : number_in<u32>(text);
        if (!n && !unchecked) {
            why = quoted + " is not a " + std::string(field) + (items.empty() ? "; give it as a number" : "; choose " + item_names(items));
            return std::nullopt;
        }
        *u = n.value_or(0);
        return value;
    }
    if (auto* i = std::get_if<i32>(&value.v)) {
        const std::optional<i32> n = number_in<i32>(text);
        if (!n && !unchecked) {
            why = quoted + " is not a whole number; give its " + std::string(field) + " as one";
            return std::nullopt;
        }
        *i = n.value_or(0);
        return value;
    }
    auto* sym = std::get_if<Symbol64>(&value.v);
    auto* raw = std::get_if<u64>(&value.v);
    if (sym == nullptr && raw == nullptr) {
        why = "its " + std::string(field) + " cannot be set from text";
        return std::nullopt;
    }
    std::optional<u64> held;
    if (text.starts_with("actor:")) {
        held = number_in<u64>(text.substr(6));
        if (!held) why = quoted + " names no object; give \"actor:<nodeid>\" with the object's nodeid as a number";
        else if (model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(*held)) == nullptr) {
            why = "no object in the level has nodeid " + std::to_string(*held);
            held.reset();
        }
    } else if (!text.empty()) {
        held = static_cast<u64>(rad_hash(std::string(text)));
    } else {
        why = "the value is empty; give an event or sound name, or \"actor:<nodeid>\"";
    }
    if (!held && !unchecked) return std::nullopt;
    if (sym != nullptr) *sym = static_cast<Symbol64>(held.value_or(0));
    else *raw = held.value_or(0);
    return value;
}

Result<persist::AuthoredCommand> no_fix(std::string code, std::string message) {
    return Result<persist::AuthoredCommand>(std::vector<Diagnostic>{need_error(code, std::move(message))});
}

Status failed(const Result<persist::AuthoredCommand>& r) {
    const std::span<const Diagnostic> why = r.diagnostics();
    return Status(std::vector<Diagnostic>(why.begin(), why.end()));
}

// One actor's fix, authored against `doc`: the level as the earlier parts of the same step leave it.
Result<persist::AuthoredCommand> author_fix(const model::Document& doc, ActorId id, const NeedRule& rule, const std::optional<std::string>& picked) {
    const model::Actor* actor = model::find_actor(doc, id);
    if (actor == nullptr) return no_fix("OBJ.NEED.GONE", "The object is no longer in the level");
    const std::string label = shown_object_name(*actor) + ": " + rule.sentence;
    switch (rule.fix) {
        case FixKind::AddComponent: {
            model::ComponentInstance init;
            init.system = rule.census ? component_system(rule.fix_arg) : system_of(rule.check == Check::Component ? rule.subject : rule.fix_arg);
            return persist::author_add_component(doc, id, std::move(init), label);
        }
        case FixKind::SetDefault:
        case FixKind::Pick: {
            if (rule.fix == FixKind::Pick && !picked) return no_fix("OBJ.NEED.PICK", shown_object_name(*actor) + ": choose a value first; this fix needs one");
            const std::optional<FieldSubject> fs = field_subject(rule.subject);
            if (!fs) return no_fix("OBJ.NEED.FIX_KIND", shown_object_name(*actor) + ": this need is fixed in its script settings, not on a field");
            const CsNameHash system = system_of(fs->type);
            const std::string_view field = fs->fields.front();
            int index = -1;
            const model::FieldValue* current = field_on(*actor, system, field, &index);
            if (current == nullptr || index < 0) return no_fix("OBJ.NEED.NO_FIELD", shown_object_name(*actor) + " has no " + std::string(field) + " to set");
            const model::ComponentInstance& comp = actor->components[static_cast<std::size_t>(index)];
            const auto slot = std::ranges::find_if(comp.fields, [&](const auto& pair) { return &pair.second == current; });
            if (slot == comp.fields.end()) return no_fix("OBJ.NEED.NO_FIELD", shown_object_name(*actor) + ": its " + std::string(field) + " holds no stored value to change");
            std::string why;
            std::optional<model::FieldValue> next = value_from_text(doc, *current, system, field, rule.fix == FixKind::Pick ? *picked : rule.fix_arg, why);
            if (!next) return no_fix("OBJ.NEED.VALUE", shown_object_name(*actor) + ": " + why);
            model::ComponentInstance after = comp;
            std::next(after.fields.begin(), std::distance(comp.fields.begin(), slot))->second = std::move(*next);
            return persist::author_replace_component(doc, id, std::move(after), label);
        }
        case FixKind::PlaceKit:
            return no_fix("OBJ.NEED.KIT_STEP", "Placing the " + rule.fix_arg + " kit is an undo step of its own; fix " + finding_code(rule) + " after this one");
        case FixKind::None:
        case FixKind::AttachGraph:
        case FixKind::OpenPanel:
            break;
    }
    return no_fix("OBJ.NEED.BY_HAND", shown_object_name(*actor) + ": " + rule.sentence + " This one is fixed by hand.");
}

// Each actor's fix is authored against the level the previous ones leave, and all of them are one undo step.
Status submit_fixes(EditorController& c, std::span<const ActorId> ids, const NeedRule& rule, const std::optional<std::string>& picked) {
    std::vector<persist::AuthoredCommand> parts;
    std::optional<model::Document> scratch;   // copied only when a later part must see an earlier one
    std::optional<model::CommandStack> scratch_stack;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        Result<persist::AuthoredCommand> part = author_fix(scratch ? *scratch : c.document(), ids[i], rule, picked);
        if (!part.has_value()) return failed(part);
        if (i + 1 < ids.size()) {
            if (!scratch) {
                scratch.emplace(c.document());
                scratch_stack.emplace(*scratch);
                // The first apply gives the copy a live index; without one every fix would index the whole level again.
                scratch_stack->apply(std::make_unique<model::CompoundCommand>(std::vector<std::unique_ptr<model::Command>>{}, std::string{}));
            }
            part.value().command->apply(scratch_stack->editor());
        }
        parts.push_back(std::move(part.value()));
    }
    const std::string label = ids.size() == 1 ? rule.sentence : "Fix for all " + std::to_string(ids.size()) + ": " + rule.sentence;
    if (parts.size() == 1) return c.submit_command(std::move(parts.front()), label);
    Result<persist::AuthoredCommand> step = persist::author_compound(std::move(parts), label);
    if (!step.has_value()) return failed(step);
    return c.submit_command(std::move(step.value()), label);
}

// A level role belongs to the level, not to one object: one kit placement fills it for every object that asked.
Status place_kit(EditorController& c, const NeedRule& rule) {
    if (detail::g_needs_mutant == detail::NeedsMutant::PlaceKitStub) return refused("OBJ.NEED.BY_HAND", rule.sentence + " This one is fixed by hand.");
    return c.restore_from_kit(rule.fix_arg, Vec3{});
}

}  // namespace

Status apply_need_fix_into(model::CompoundCommand& compound, EditorController& c, ActorId id, const NeedRule& rule,
                           std::optional<std::string> picked) {
    if (c.edit_locked()) return refused("OBJ.NEED.LOCKED", "The level is locked for editing");
    if (detail::g_needs_mutant == detail::NeedsMutant::ComposeOutside) return apply_need_fixes(c, std::span<const ActorId>(&id, 1), rule, std::move(picked));
    // The fix must see what the compound's earlier parts make, such as the actor a placement creates.
    model::Document after = c.document();
    {
        model::CommandStack stack(after);
        compound.apply(stack.editor());
    }
    Result<persist::AuthoredCommand> part = author_fix(after, id, rule, picked);
    if (!part.has_value()) return failed(part);
    std::vector<std::unique_ptr<model::Command>> parts;
    const std::string label = compound.label();
    parts.push_back(std::make_unique<model::CompoundCommand>(std::move(compound)));
    parts.push_back(std::move(part.value().command));
    compound = model::CompoundCommand(std::move(parts), label);
    return {};
}

Result<persist::AuthoredCommand> author_need_fix(const model::Document& doc, ActorId id, const NeedRule& rule,
                                                 std::optional<std::string> picked) {
    return author_fix(doc, id, rule, picked);
}

Status apply_need_fixes(EditorController& c, std::span<const ActorId> ids, const NeedRule& rule, std::optional<std::string> picked) {
    if (ids.empty()) return refused("OBJ.NEED.NONE", "No object was chosen to fix");
    if (c.edit_locked()) return refused("OBJ.NEED.LOCKED", "The level is locked for editing");
    if (rule.fix == FixKind::PlaceKit) return place_kit(c, rule);
    if (detail::g_needs_mutant == detail::NeedsMutant::ThreeUndos) {
        for (ActorId id : ids) {
            if (Status s = submit_fixes(c, std::span<const ActorId>(&id, 1), rule, picked); !s.ok()) return s;
        }
        return {};
    }
    return submit_fixes(c, ids, rule, picked);
}

Status apply_need_fix_by_code(EditorController& c, std::string_view code, std::span<const ActorId> ids,
                              std::optional<std::string> picked, bool unattended) {
    constexpr std::string_view kPrefix = "OBJ.NEED.";
    const NeedRule* rule = code.starts_with(kPrefix) ? editor_registry().find(code.substr(kPrefix.size())) : nullptr;
    if (rule == nullptr) return refused("OBJ.NEED.UNKNOWN", "No object need " + std::string(code) + "; the needs list may have been reloaded");
    if (unattended && !auto_fixable(rule->fix)) return refused("OBJ.NEED.BY_HAND", rule->sentence + " Choose the value in Details.");
    return apply_need_fixes(c, ids, *rule, std::move(picked));
}

NeedsRegistry& editor_registry() {
    static NeedsRegistry registry;
    return registry;
}

}  // namespace echo::ui::needs
