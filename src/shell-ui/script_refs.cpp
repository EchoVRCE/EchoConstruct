#include <ui/script_refs.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/persistence/minted_name.hpp>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/event_registry.hpp>
#include <ui/event_xref.hpp>
#include <ui/object_ref.hpp>
#include <ui/script_export.hpp>
#include <ui/object_names.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <iterator>
#include <cstdio>
#include <memory>

namespace echo::ui {
namespace {

bool is_event(u64 v) noexcept { return v != 0 && v != ~0ull; }

bool equal_folded(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

bool contains_folded(std::string_view text, std::string_view needle) {
    return std::search(text.begin(), text.end(), needle.begin(), needle.end(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           }) != text.end();
}

std::string node_title(const script::NodeCatalog* cat, const script::GraphNode& n) {
    if (n.raw) return n.raw->node.type_class;
    const script::NodeTypeInfo* e = cat != nullptr ? cat->find(n.type) : nullptr;
    if (e != nullptr && (e->role == script::NodeRole::GetVariable || e->role == script::NodeRole::SetVariable)) {
        return std::string(e->role == script::NodeRole::GetVariable ? "Get " : "Set ") + (n.variable.empty() ? "(no variable)" : n.variable);
    }
    return e != nullptr ? e->friendly : n.type;
}

std::string actor_label(const model::Document& doc, ActorId id) {
    if (const ObjectRefIndex& refs = object_refs(); refs.describes(doc)) {
        if (const ObjectRef* r = refs.by_actor(id)) return r->label;
    }
    const model::Actor* a = model::find_actor(doc, id);
    if (a == nullptr) return "Missing object";
    return shown_object_name(*a);
}

}  // namespace

const char* script_ref_kind_name(ScriptRefKind k) noexcept {
    switch (k) {
    case ScriptRefKind::Sender: return "sender";
    case ScriptRefKind::Listener: return "listener";
    case ScriptRefKind::Use: return "use";
    case ScriptRefKind::Match: return "match";
    }
    return "match";
}

std::string script_host_label(const model::Document& doc, ActorId host) { return actor_label(doc, host); }

ScriptRef ScriptRefIndex::row(const Node& n, ScriptRefKind kind, std::string detail) const {
    return {kind, n.graph, n.id, n.title, n.host, n.host_label, false, std::move(detail)};
}

std::string_view ScriptRefIndex::event_name(u64 hash) const {
    const auto it = event_names_.find(hash);
    return it == event_names_.end() ? std::string_view{} : std::string_view(it->second);
}

std::vector<u64> ScriptRefIndex::events_named(std::string_view name) const {
    std::vector<u64> out;
    const auto add = [&](u64 h) {
        if (event_names_.contains(h) && std::find(out.begin(), out.end(), h) == out.end()) out.push_back(h);
    };
    if (name.size() == 16) {
        u64 h = 0;
        if (const auto r = std::from_chars(name.data(), name.data() + 16, h, 16); r.ec == std::errc{} && r.ptr == name.data() + 16) add(h);
    }
    add(rad_hash_seeded(~0ull, name));
    if (!map_.empty()) add(rad_hash_seeded(~0ull, map_ + "/" + std::string(name)));
    for (const auto& [hash, full] : event_names_) {
        const std::size_t slash = full.rfind('/');
        if (equal_folded(full, name) || (slash != std::string::npos && equal_folded(std::string_view(full).substr(slash + 1), name))) add(hash);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<ScriptRef> ScriptRefIndex::refs_for_event(std::string_view name) const {
    std::vector<ScriptRef> out;
    for (const u64 hash : events_named(name)) {
        std::vector<ScriptRef> rows = refs_for_event(hash);
        out.insert(out.end(), std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
    }
    return out;
}

std::vector<ScriptRef> ScriptRefIndex::refs_for_event(u64 hash) const {
    std::vector<ScriptRef> out;
    const std::string detail(event_name(hash));
    for (const Node& n : nodes_) {
        if (std::find(n.sends.begin(), n.sends.end(), hash) != n.sends.end()) out.push_back(row(n, ScriptRefKind::Sender, detail));
    }
    for (const Node& n : nodes_) {
        if (std::find(n.listens.begin(), n.listens.end(), hash) != n.listens.end()) out.push_back(row(n, ScriptRefKind::Listener, detail));
    }
    if (const auto it = stock_.find(hash); it != stock_.end()) {
        for (const StockRow& s : it->second) out.push_back({s.kind, {}, 0, s.title, s.host, s.host_label, true, detail});
    }
    return out;
}

std::vector<ScriptRef> ScriptRefIndex::refs_for_variable(std::string_view graph, std::string_view variable) const {
    std::vector<ScriptRef> out;
    if (variable.empty()) return out;
    for (const Node& n : nodes_) {
        if (n.graph == graph && n.variable == variable) out.push_back(row(n, ScriptRefKind::Use, std::string(variable)));
    }
    return out;
}

std::vector<ScriptRef> ScriptRefIndex::search(std::string_view text, std::size_t limit) const {
    std::vector<ScriptRef> out;
    if (text.empty()) return out;
    for (const Node& n : nodes_) {
        if (out.size() >= limit) break;
        std::string detail;
        if (contains_folded(n.title, text) || contains_folded(n.variable, text)) {
            detail = n.title;
        } else {
            for (const std::vector<u64>* list : {&n.sends, &n.listens}) {
                for (const u64 h : *list) {
                    if (detail.empty() && contains_folded(event_name(h), text)) detail = std::string(event_name(h));
                }
            }
            for (const std::string& t : n.texts) {
                if (detail.empty() && contains_folded(t, text)) detail = t;
            }
        }
        if (!detail.empty()) out.push_back(row(n, ScriptRefKind::Match, std::move(detail)));
    }
    return out;
}

std::optional<u64> ScriptRefIndex::event_of(std::string_view graph, u32 node) const {
    for (const Node& n : nodes_) {
        if (n.graph != graph || n.id != node) continue;
        if (!n.sends.empty()) return n.sends.front();
        if (!n.listens.empty()) return n.listens.front();
    }
    return std::nullopt;
}

ScriptRefIndex build_script_refs(const script::GraphStore& store, const model::Document& doc, std::string_view map) {
    ScriptRefIndex index;
    index.map_ = map;
    const script::NodeCatalog*   cat = script_catalog(nullptr);
    const script::EventRegistry& registry = editor_event_registry();
    const bool                   registry_current = !map.empty() && registry.map() == map;

    std::unordered_map<std::string, std::pair<ActorId, std::size_t>> hosts;   // graph -> its first host, and how many
    if (!map.empty()) {
        for (const script::Attached& a : script::attached_scripts(doc, store, map)) {
            if (!a.graph) continue;
            ++hosts.try_emplace(*a.graph, a.actor, 0).first->second.second;
        }
    }
    const auto name_event = [&](u64 hash) {
        if (index.event_names_.contains(hash)) return;
        const script::EventRef* e = registry_current ? registry.find(hash) : nullptr;
        index.event_names_.emplace(hash, e != nullptr && !e->name.empty() ? e->name : foundation::id_name(hash, foundation::IdKind::Event));
    };

    for (const std::string& name : store.names()) {
        const std::shared_ptr<const script::AuthoredGraph> graph = store.get(name);
        if (!graph) continue;
        ActorId     host{};
        std::string host_label = "Not attached";
        if (const auto h = hosts.find(name); h != hosts.end()) {
            host = h->second.first;
            host_label = actor_label(doc, host);
            if (h->second.second > 1) host_label += " and " + std::to_string(h->second.second - 1) + " more";
        }
        for (const script::GraphNode& n : graph->nodes) {
            ScriptRefIndex::Node entry{name, n.id, node_title(cat, n), n.variable, {}, {}, {}, host, host_label};
            const std::string_view send_port = script::event_send_port(n.type);
            const bool send = !send_port.empty();
            if (send || n.type == script::kOnEventType) {
                const std::size_t events = send ? 1 : script::event_count(n);
                for (std::size_t k = 0; k < events; ++k) {
                    const auto ev = n.literals.find(send ? std::string(send_port) : script::listener_literal("event", k));
                    if (ev == n.literals.end() || !is_event(ev->second.bits)) continue;
                    (send ? entry.sends : entry.listens).push_back(ev->second.bits);
                    name_event(ev->second.bits);
                }
            }
            for (const auto& [port, lit] : n.literals) {
                if ((lit.type == script::PinType::Text || lit.type == script::PinType::FixedText) && !lit.text.empty()) entry.texts.push_back(lit.text);
            }
            index.nodes_.push_back(std::move(entry));
        }
    }

    if (registry_current) {
        for (const auto& [hash, name] : index.event_names_) {
            const script::EventRef* e = registry.find(hash);
            if (e == nullptr) continue;
            std::vector<ScriptRefIndex::StockRow>& rows = index.stock_[hash];
            for (const script::EventSource& s : e->sources) {
                if (s.kind == script::EventSourceKind::ScriptSend && s.asset != 0) continue;   // a graph of the level: walked above
                const bool by_actor = s.kind == script::EventSourceKind::TriggerEnter || s.kind == script::EventSourceKind::TriggerExit ||
                                      s.kind == script::EventSourceKind::StockButton;
                rows.push_back({ScriptRefKind::Sender, std::string(script::event_kind_label(s.kind)) + " (stock)", by_actor ? s.actor : ActorId{},
                                by_actor ? actor_label(doc, s.actor) : s.label});
            }
            if (e->stock) rows.push_back({ScriptRefKind::Listener, "Shipped scripts (stock)", ActorId{}, "Every level"});
        }
    }
    return index;
}

const ScriptRefIndex& ScriptRefCache::get(const script::GraphStore& store, const model::Document& doc, u64 document_revision,
                                          std::string_view map) {
    const std::string keyed(registry_map_ ? std::string_view(editor_event_registry().map()) : map);
    const bool current = built_ && store_ == &store && doc_ == &doc && store_revision_ == store.revision() &&
                         doc_revision_ == document_revision && map_ == keyed;
    if (current && !every_call_) return index_;
    index_ = build_script_refs(store, doc, keyed);
    map_ = keyed;
    store_ = &store;
    doc_ = &doc;
    store_revision_ = store.revision();
    doc_revision_ = document_revision;
    built_ = true;
    ++builds_;
    return index_;
}

ScriptRefCache& script_refs_cache() {
    static ScriptRefCache cache;
    return cache;
}

}  // namespace echo::ui
