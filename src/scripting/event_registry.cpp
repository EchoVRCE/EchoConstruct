#include <echo/scripting/event_registry.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>

#include <echo/document-model/document.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/spec-registry/registry.hpp>

namespace echo::script {
namespace {

constexpr std::string_view kSendEventGlobalType = "SendEventGlobalNode";

struct StockName {
    u64         hash;
    const char* name;
};
constexpr StockName kStockDebugNames[] = {
#include "stock_debug_names.inc"
};

const char* stock_debug_name(u64 hash) {
    const auto it = std::lower_bound(std::begin(kStockDebugNames), std::end(kStockDebugNames), hash,
                                     [](const StockName& s, u64 h) { return s.hash < h; });
    return it != std::end(kStockDebugNames) && it->hash == hash ? it->name : nullptr;
}

std::string hex16(u64 v) {
    char buf[17]{};
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::optional<u64> parse_hex(std::string_view s) {
    if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
    u64 v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::vector<std::string_view> split(std::string_view line, char sep) {
    std::vector<std::string_view> out;
    for (size_t start = 0;;) {
        const size_t at = line.find(sep, start);
        out.push_back(line.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
        if (at == std::string_view::npos) return out;
        start = at + 1;
    }
}

Diagnostic table_error(const std::filesystem::path& file, std::string message) {
    return {Severity::Blocking, "SCR.EVENTS.TABLE", std::move(message), echo::generic_path_utf8(file), std::nullopt};
}

// A CEventCR enter/exit of 0 or all ones means "no event" (the owner's exitevent 0xFFFFFFFFFFFFFFFF).
bool is_event(u64 v) noexcept { return v != 0 && v != ~0ull; }

std::optional<u64> symbol_bits(const model::FieldValue& v) {
    if (const auto* s = std::get_if<Symbol64>(&v.v)) return static_cast<u64>(*s);
    if (const auto* u = std::get_if<u64>(&v.v)) return *u;
    return std::nullopt;
}

std::optional<FieldId> field_named(const registry::CrLayout& layout, std::string_view name) {
    if (layout.record == nullptr) return std::nullopt;
    for (const registry::FieldSpec& f : layout.record->fields) {
        if (f.name == name) return f.id;
    }
    return std::nullopt;
}

const model::FieldValue* field_of(const model::ComponentInstance& c, FieldId id) {
    for (const auto& [fid, value] : c.fields) {
        if (fid == id) return &value;
    }
    return nullptr;
}

}  // namespace

std::string_view event_kind_label(EventSourceKind k) noexcept {
    switch (k) {
        case EventSourceKind::TriggerEnter: return "Trigger enter";
        case EventSourceKind::TriggerExit:  return "Trigger exit";
        case EventSourceKind::StockButton:  return "Button";
        case EventSourceKind::ScriptSend:   return "Script";
        case EventSourceKind::Engine:       return "Engine";
        case EventSourceKind::ModePhase:    return "Mode phase";
        case EventSourceKind::ScreenButton: return "Screen button";
    }
    return "?";
}

std::string_view event_send_port(std::string_view node_type) {
    if (perf::mutant("event-sends-two-types") && node_type != kSendEventGlobalType && node_type != kSendEventType) return {};
    for (const auto& [type, port] : kEventSendPorts) {
        if (type == node_type) return port;
    }
    return {};
}

Result<EventTables> load_event_tables(const std::filesystem::path& data_dir) {
    EventTables t;
    const std::filesystem::path roles_file = data_dir / "scripts" / "event_roles.tsv";
    std::ifstream roles(roles_file);
    if (!roles) return std::vector<Diagnostic>{table_error(roles_file, "cannot open the event roles table")};
    std::string line;
    while (std::getline(roles, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.starts_with("table\t")) continue;
        const auto cols = split(line, '\t');
        if (cols[0] != "sole_listener" && cols[0] != "request") continue;
        const std::optional<u64> event = cols.size() >= 6 ? parse_hex(cols[2]) : std::nullopt;
        if (!event) return std::vector<Diagnostic>{table_error(roles_file, "malformed row: " + line)};
        EventTables::Role role{*event, std::string(cols[3]), {}, {}};
        if (cols[0] == "sole_listener") {
            if (const auto asset = parse_hex(cols[1])) role.listeners.push_back(*asset);
        } else if (cols[0] == "request") {
            const std::string_view detail = cols[5];
            role.role = std::string(detail.substr(0, detail.find(';')));
            constexpr std::string_view kHost = "listener on the mode host ";
            if (const size_t at = detail.find(kHost); at != std::string_view::npos) {
                if (const auto asset = parse_hex(detail.substr(at + kHost.size(), 16))) role.listeners.push_back(*asset);
            }
        }
        t.roles.push_back(std::move(role));
    }

    const std::filesystem::path events_file = data_dir / "script_events.tsv";
    std::ifstream events(events_file);
    if (!events) return std::vector<Diagnostic>{table_error(events_file, "cannot open the stock events table")};
    while (std::getline(events, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.starts_with("event\t")) continue;
        const auto               cols  = split(line, '\t');
        const std::optional<u64> event = parse_hex(cols[0]);
        if (!event) return std::vector<Diagnostic>{table_error(events_file, "malformed row: " + line)};
        t.stock_events.push_back(*event);
        if (cols.size() >= 3 && cols[2] != "0") t.stock_sent.push_back(*event);
        if (cols.size() >= 3 && cols[1] == "0" && cols[2] == "0") t.engine_sent.push_back(*event);
        if (cols.size() >= 5 && !cols[4].empty()) {
            if (cols[4] != "no") return std::vector<Diagnostic>{table_error(events_file, "malformed row: " + line)};
            if (stock_debug_name(*event) != nullptr)
                return std::vector<Diagnostic>{table_error(events_file, "marks a named event unnamed: " + line)};
            t.unnamed.push_back(*event);
        }
    }

    const std::filesystem::path raised_file = data_dir / "scripts" / "engine_events.tsv";
    std::ifstream raised(raised_file);
    if (!raised) return std::vector<Diagnostic>{table_error(raised_file, "cannot open the engine events table")};
    while (std::getline(raised, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] != '#') t.raised.push_back(static_cast<u64>(rad_hash(line)));
    }
    return t;
}

EventRef& EventRegistry::entry(u64 hash) {
    const auto [it, added] = index_.try_emplace(hash, events_.size());
    if (added) {
        const char* stock = stock_debug_name(hash);
        events_.push_back({hash, stock ? stock : hex16(hash), {}, {}, false});
    }
    return events_[it->second];
}

static bool spells_itself(const Literal& event) {
    return !event.text.empty() && is_event(event.bits) && static_cast<u64>(rad_hash(event.text)) == event.bits;
}

void EventRegistry::rebuild(const model::Document& doc, const GraphStore* graphs, std::string_view map,
                            const EventTables& tables) {
    events_.clear();
    index_.clear();
    map_ = map;
    refusal_.clear();

    std::unordered_map<u64, std::vector<ActorId>> hosts_of_asset;
    const Result<CsNameHash> script_system = script_component_system();
    const registry::CrLayout* script_layout =
        script_system.has_value() ? registry::cr_layout_for_system(script_system.value()) : nullptr;
    const std::optional<FieldId> script_asset = script_layout ? field_named(*script_layout, "scriptasset") : std::nullopt;

    const registry::CrLayout* trigger_layout = registry::cr_layout_for_type(registry::type_key_of_name("CEventCRWin10"));
    const CsNameHash trigger_system = trigger_layout ? registry::system_key_of(*trigger_layout) : CsNameHash{};
    const std::optional<FieldId> enter = trigger_layout ? field_named(*trigger_layout, "enterevent") : std::nullopt;
    const std::optional<FieldId> exit = trigger_layout ? field_named(*trigger_layout, "exitevent") : std::nullopt;

    const registry::CrLayout* button_layout = registry::cr_layout_for_type(registry::type_key_of_name("CR15ButtonInteractCRWin10"));
    const CsNameHash button_system = button_layout ? registry::system_key_of(*button_layout) : CsNameHash{};
    std::vector<FieldId> button_events;
    if (button_layout) {
        for (std::string_view name : {"pressedevent", "pressstartedevent", "releasedevent", "fullydepressedevent"}) {
            if (const std::optional<FieldId> field = field_named(*button_layout, name)) button_events.push_back(*field);
        }
    }

    for (const model::Actor* actor_ptr : model::actors_in_canonical_order(doc)) {
        const model::Actor& actor = *actor_ptr;
        for (const model::ComponentInstance& c : actor.components) {
            if (trigger_layout && c.system == trigger_system) {
                const auto add = [&](std::optional<FieldId> field, EventSourceKind kind) {
                    const model::FieldValue* v = field ? field_of(c, *field) : nullptr;
                    const std::optional<u64> hash = v ? symbol_bits(*v) : std::nullopt;
                    if (hash && is_event(*hash)) entry(*hash).sources.push_back({kind, actor.id, 0, 0, actor.name});
                };
                add(enter, EventSourceKind::TriggerEnter);
                add(exit, EventSourceKind::TriggerExit);
            } else if (button_layout && c.system == button_system) {
                for (const FieldId field : button_events) {
                    const model::FieldValue* v = field_of(c, field);
                    const std::optional<u64> hash = v ? symbol_bits(*v) : std::nullopt;
                    if (hash && is_event(*hash)) entry(*hash).sources.push_back({EventSourceKind::StockButton, actor.id, 0, 0, actor.name});
                }
            } else if (script_asset && c.system == script_system.value()) {
                const model::FieldValue* v = field_of(c, *script_asset);
                if (const std::optional<u64> asset = v ? symbol_bits(*v) : std::nullopt) hosts_of_asset[*asset].push_back(actor.id);
            }
        }
    }

    const auto listen = [&](EventRef& e, u64 asset, u64 node) {
        const auto hosts = hosts_of_asset.find(asset);
        if (hosts == hosts_of_asset.end()) {
            e.listeners.push_back({asset, ActorId{}, node});
            return;
        }
        for (const ActorId host : hosts->second) e.listeners.push_back({asset, host, node});
    };

    if (graphs != nullptr) {
        for (const std::string& name : graphs->names()) {
            const std::shared_ptr<const AuthoredGraph> graph = graphs->get(name);
            const Result<keys::MapScopedKey> key = keys::map_scoped(map, name);
            if (!graph || !key.has_value()) continue;
            const u64 asset = static_cast<u64>(key.value().hash);
            for (const GraphNode& n : graph->nodes) {
                const std::string_view send_port = event_send_port(n.type);
                const bool send = !send_port.empty();
                if (!send && n.type != kOnEventType) continue;
                const std::size_t events = send ? 1 : event_count(n);
                for (std::size_t k = 0; k < events; ++k) {
                    const auto ev = n.literals.find(send ? std::string(send_port) : listener_literal("event", k));
                    if (ev == n.literals.end() || !is_event(ev->second.bits)) continue;
                    EventRef& e = entry(ev->second.bits);
                    if (spells_itself(ev->second) && stock_debug_name(e.hash) == nullptr) e.name = ev->second.text;
                    if (send) {
                        e.sources.push_back({EventSourceKind::ScriptSend, ActorId{}, asset, n.id, name});
                    } else {
                        listen(e, asset, n.id);
                    }
                }
            }
        }
    }

    for (const EventTables::Role& role : tables.roles) {
        EventRef& e = entry(role.event);
        if (!role.role.empty()) e.sources.push_back({EventSourceKind::ModePhase, ActorId{}, 0, 0, role.role});
        for (const u64 asset : role.listeners) {
            const bool known = std::any_of(e.listeners.begin(), e.listeners.end(),
                                           [&](const EventListener& l) { return l.asset == asset && l.node == 0; });
            if (!known) listen(e, asset, 0);
        }
    }

    for (const StockName& s : kStockDebugNames) {
        const std::string_view name = s.name;
        if (name.starts_with("nevt_") || name.starts_with("nevent_")) {
            entry(s.hash).sources.push_back({EventSourceKind::Engine, ActorId{}, 0, 0, "engine"});
        }
    }
    for (const u64 event : tables.engine_sent) entry(event).sources.push_back({EventSourceKind::Engine, ActorId{}, 0, 0, "engine"});
    // Named ones only: an unnamed event is one code generation cannot subscribe to, so no picker offers it.
    for (const u64 event : tables.stock_sent) {
        if (stock_debug_name(event) != nullptr) entry(event).sources.push_back({EventSourceKind::ScriptSend, ActorId{}, 0, 0, "stock scripts"});
    }
    for (const u64 event : tables.stock_events) {
        EventRef& e = entry(event);
        e.stock = true;
        if (stock_debug_name(event) == nullptr) e.name = std::string(kUnnamedEventLabel);
    }
    for (const u64 event : tables.unnamed) entry(event).name = std::string(kUnnamedNetworkEventLabel);
    for (const u64 event : tables.raised) {
        if (const auto mentioned = index_.find(event); mentioned != index_.end()) events_[mentioned->second].stock = true;
    }
}

const EventRef* EventRegistry::find(u64 hash) const {
    const auto it = index_.find(hash);
    return it == index_.end() ? nullptr : &events_[it->second];
}

std::span<const EventRef> EventRegistry::all() const { return events_; }

std::vector<const EventRef*> EventRegistry::filtered_mask(u32 kind_mask) const {
    std::vector<const EventRef*> out;
    for (const EventRef& e : events_) {
        const bool match = std::any_of(e.sources.begin(), e.sources.end(),
                                       [&](const EventSource& s) { return (kind_mask & event_kind_bit(s.kind)) != 0; });
        if (match) out.push_back(&e);
    }
    return out;
}

std::vector<const EventRef*> EventRegistry::filtered(EventSourceKind kind) const {
    return filtered_mask(event_kind_bit(kind));
}

u64 EventRegistry::mint(std::string_view map, std::string_view local_name) {
    refusal_.clear();
    const Result<keys::MapScopedKey> key = keys::map_scoped(map, local_name);
    if (!key.has_value()) {
        refusal_ = key.diagnostics().empty() ? "the event name is not valid" : key.diagnostics().front().message;
        return 0;
    }
    const u64 hash = static_cast<u64>(key.value().hash);
    if (!is_event(hash)) {
        refusal_ = "\"" + key.value().name + "\" hashes to a reserved value; choose another name";
        return 0;
    }
    if (const EventRef* existing = find(hash)) {
        refusal_ = existing->name == key.value().name
                       ? "an event named \"" + key.value().name + "\" already exists"
                       : "\"" + key.value().name + "\" has the same hash as the event \"" + existing->name +
                             "\"; choose another name";
        return 0;
    }
    entry(hash);
    events_[index_.at(hash)].name = key.value().name;
    events_[index_.at(hash)].map_scoped = true;
    return hash;
}

std::string EventRegistry::free_local_name(std::string_view map, std::string_view base) const {
    for (int n = 1; n <= 1000; ++n) {
        std::string name(base);
        if (n > 1) name += "_" + std::to_string(n);
        const Result<keys::MapScopedKey> key = keys::map_scoped(map, name);
        if (!key.has_value()) return {};
        const u64 hash = static_cast<u64>(key.value().hash);
        if (is_event(hash) && find(hash) == nullptr) return name;
    }
    return {};
}

bool EventRegistry::restore(std::string_view full_name, u64 hash) {
    refusal_.clear();
    const std::size_t slash = full_name.find('/');
    bool derives = false;
    if (slash == std::string_view::npos) {
        derives = !full_name.empty() && static_cast<u64>(rad_hash(full_name)) == hash;
    } else {
        const Result<keys::MapScopedKey> key = keys::map_scoped(full_name.substr(0, slash), full_name.substr(slash + 1));
        derives = key.has_value() && static_cast<u64>(key.value().hash) == hash && key.value().name == full_name;
    }
    if (!derives || !is_event(hash)) {
        refusal_ = "the saved event \"" + std::string(full_name) + "\" was saved under another event's id";
        return false;
    }
    if (const EventRef* existing = find(hash); existing != nullptr && existing->map_scoped && existing->name != full_name) {
        refusal_ = "the saved event \"" + std::string(full_name) + "\" has the same hash as \"" + existing->name + "\"";
        return false;
    }
    EventRef& e = entry(hash);
    e.name = std::string(full_name);
    e.map_scoped = true;
    return true;
}

std::string event_shown_name(const EventRef& e) {
    return e.name.empty() || e.name == hex16(e.hash) ? foundation::id_name(e.hash, foundation::IdKind::Event) : e.name;
}

EventMatch event_by_name(const EventRegistry& events, std::string_view text) {
    std::vector<const EventRef*> named;
    for (const EventRef& e : events.all()) {
        const std::size_t slash = e.name.find('/');
        const bool        local = slash != std::string::npos && std::string_view(e.name).substr(slash + 1) == text;
        if (e.name == text || local) named.push_back(&e);
    }
    if (std::ranges::any_of(named, [](const EventRef* e) { return event_has_sender(*e); })) {
        std::erase_if(named, [](const EventRef* e) { return !event_has_sender(*e); });
    }
    if (named.size() == 1) return {named.front(), {}};
    EventMatch out;
    for (const EventRef* e : named) out.choices.push_back(e->name);
    std::ranges::sort(out.choices);
    return out;
}

std::vector<std::pair<u64, std::string>> project_event_names(const EventRegistry* project) {
    std::vector<std::pair<u64, std::string>> out;
    if (project == nullptr) return out;
    for (const EventRef& e : project->all()) {
        if (e.map_scoped) out.emplace_back(e.hash, e.name);
    }
    return out;
}

bool event_has_name(u64 event, const EventRegistry* project) {
    if (stock_debug_name(event) != nullptr) return true;
    const EventRef* kept = project != nullptr ? project->find(event) : nullptr;
    return kept != nullptr && kept->map_scoped;
}

std::vector<UnnamedListen> unnamed_listened_events(const AuthoredGraph& graph, const EventRegistry* project) {
    std::vector<UnnamedListen> out;
    for (const GraphNode& n : graph.nodes) {
        if (n.type != kOnEventType) continue;
        for (std::size_t k = 0; k < event_count(n); ++k) {
            const auto ev = n.literals.find(listener_literal("event", k));
            if (ev == n.literals.end() || !is_event(ev->second.bits) || spells_itself(ev->second) || event_has_name(ev->second.bits, project)) continue;
            out.push_back({n.id, ev->second.bits});
        }
    }
    return out;
}

std::vector<std::pair<u64, std::string>> literal_event_names(const AuthoredGraph& graph) {
    std::vector<std::pair<u64, std::string>> out;
    for (const GraphNode& n : graph.nodes) {
        if (n.type != kOnEventType) continue;
        for (std::size_t k = 0; k < event_count(n); ++k) {
            const auto ev = n.literals.find(listener_literal("event", k));
            if (ev != n.literals.end() && spells_itself(ev->second)) out.emplace_back(ev->second.bits, ev->second.text);
        }
    }
    return out;
}

void name_event_literals(AuthoredGraph& graph, const EventRegistry& project) {
    const auto name = [&](GraphNode& n, const std::string& port) {
        const auto ev = n.literals.find(port);
        if (ev == n.literals.end() || !ev->second.text.empty()) return;
        const EventRef* kept = project.find(ev->second.bits);
        if (kept != nullptr && kept->map_scoped) ev->second.text = kept->name;
    };
    for (GraphNode& n : graph.nodes) {
        if (n.type == kOnEventType) {
            for (std::size_t k = 0; k < event_count(n); ++k) name(n, listener_literal("event", k));
        } else if (const std::string_view port = event_send_port(n.type); !port.empty()) {
            name(n, std::string(port));
        }
    }
}

}  // namespace echo::script
