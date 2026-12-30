#include <ui/find_index.hpp>

#include <algorithm>
#include <cctype>
#include <unordered_map>

#include <ui/controller.hpp>
#include <ui/event_xref.hpp>
#include <ui/object_ref.hpp>
#include <ui/views.hpp>

namespace echo::ui {
namespace {

FindMutant g_mutant = FindMutant::None;
u64        g_builds = 0;

std::string fold(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

FindIndex::Key key_of(const EditorController& c) {
    return {&c.document(), c.counters().publishes, c.counters().resets, c.label_revision(), c.visibility().generation,
            editor_event_registry().all().size()};
}

const char* kEventWhyNot = "Event names are the game's own: choose another event in the object's field, or change it in its graph.";

}  // namespace

std::string_view find_kind_noun(FindKind k) noexcept {
    switch (k) {
    case FindKind::Name: return "Name";
    case FindKind::Model: return "Model";
    case FindKind::Material: return "Material";
    case FindKind::Event: return "Event";
    }
    return "Name";
}

std::string_view find_scope_noun(FindScope s) noexcept {
    switch (s) {
    case FindScope::All: return "Everything";
    case FindScope::Names: return "Names";
    case FindScope::Models: return "Models";
    case FindScope::Materials: return "Materials";
    case FindScope::Events: return "Events";
    }
    return "Everything";
}

bool scope_takes(FindScope s, FindKind k) noexcept {
    switch (s) {
    case FindScope::All: return true;
    case FindScope::Names: return k == FindKind::Name;
    case FindScope::Models: return k == FindKind::Model;
    case FindScope::Materials: return k == FindKind::Material;
    case FindScope::Events: return k == FindKind::Event;
    }
    return false;
}

void set_find_mutant(FindMutant m) noexcept { g_mutant = m; }

u64 find_index_builds() noexcept { return g_builds; }

FindIndex build_find_index(const EditorController& c) {
    FindIndex index;
    index.key = key_of(c);
    if (!c.session().is_open()) return index;
    const model::Document&  doc = c.document();
    const ActorVisibility&  view = c.visibility();
    const NameTable&        names = c.session().names();
    ActorOutline            outline;
    outline.rebuild_for(c);

    std::vector<ActorId>                 statics;
    std::unordered_map<u32, std::size_t> actor_at;   // actor id -> index in doc.actors
    std::vector<std::string>             labels(doc.actors.size());
    const auto skipped = [&](const model::Actor& a) {
        return g_mutant == FindMutant::SkipHidden && view.hidden_tree.contains(static_cast<u32>(a.id));
    };
    const auto add = [&](FindKind kind, std::size_t at, std::string text, std::string field, std::string why_not, u32 slot = 0) {
        const model::Actor& a = doc.actors[at];
        FindEntry e;
        e.kind    = kind;
        e.actor   = a.id;
        e.slot    = slot;
        e.folded  = fold(text);
        e.text    = std::move(text);
        e.object  = labels[at];
        e.field   = std::move(field);
        e.why_not = std::move(why_not);
        e.hidden  = view.hidden_tree.contains(static_cast<u32>(a.id));
        e.locked  = view.locked.contains(static_cast<u32>(a.id));
        index.entries.push_back(std::move(e));
    };

    for (std::size_t i = 0; i < doc.actors.size() && i < outline.size(); ++i) {
        const model::Actor& a = doc.actors[i];
        actor_at[static_cast<u32>(a.id)] = i;
        labels[i] = object_ref_label(doc, a, names);
        if (skipped(a)) continue;
        const OutlineEntry& row = outline[static_cast<u32>(i)];
        add(FindKind::Name, i, row.label, "Name", {});
        if (!row.asset_name.empty()) {
            const bool is_static = row.kind == ActorKind::StaticMesh;
            add(FindKind::Model, i, row.asset_name, "Model",
                is_static ? std::string{} : "Only plain props change model here. Use Model > Change in Details.");
            if (is_static) statics.push_back(a.id);
        }
    }

    const std::vector<std::vector<EditorController::PropMaterialSlot>> slots = c.prop_material_slots(statics);
    for (std::size_t s = 0; s < statics.size() && s < slots.size(); ++s) {
        const std::size_t at = actor_at.at(static_cast<u32>(statics[s]));
        for (std::size_t k = 0; k < slots[s].size(); ++k) {
            add(FindKind::Material, at, c.material_display_name(slots[s][k].named), "Material slot " + std::to_string(k + 1), {}, static_cast<u32>(k));
        }
    }

    for (const script::EventRef& event : editor_event_registry().all()) {
        if (event.name.empty()) continue;
        for (const script::EventSource& source : event.sources) {
            const auto at = actor_at.find(static_cast<u32>(source.actor));
            if (at == actor_at.end() || skipped(doc.actors[at->second])) continue;
            add(FindKind::Event, at->second, event.name, std::string(script::event_kind_label(source.kind)) + " event", kEventWhyNot);
        }
        for (const script::EventListener& listener : event.listeners) {
            const auto at = actor_at.find(static_cast<u32>(listener.host));
            if (at == actor_at.end() || skipped(doc.actors[at->second])) continue;
            add(FindKind::Event, at->second, event.name, "Listens for", kEventWhyNot);
        }
    }
    return index;
}

const FindIndex& find_index(const EditorController& c) {
    static FindIndex cached;
    static bool      built = false;
    if (!built || !(cached.key == key_of(c)) || g_mutant == FindMutant::PerCallRebuild) {
        cached = build_find_index(c);
        built  = true;
        ++g_builds;
    }
    return cached;
}

std::vector<FindHit> query(const FindIndex& index, std::string_view text, FindScope scope) {
    std::vector<FindHit> hits;
    const std::string    needle = fold(text);
    if (needle.find_first_not_of(' ') == std::string::npos) return hits;
    for (const FindEntry& e : index.entries) {
        if (scope_takes(scope, e.kind) && e.folded.find(needle) != std::string::npos) hits.push_back({&e});
    }
    return hits;
}

std::string replace_plain(std::string_view text, std::string_view find, std::string_view with) {
    if (find.empty()) return std::string(text);
    const std::string folded = fold(text), needle = fold(find);
    std::string       out;
    std::size_t       from = 0;
    for (std::size_t at = folded.find(needle); at != std::string::npos; at = folded.find(needle, from)) {
        out.append(text.substr(from, at - from));
        out.append(with);
        from = at + needle.size();
    }
    out.append(text.substr(from));
    return out;
}

std::vector<ActorId> in_scene_order(const EditorController& c, std::span<const ActorId> ids) {
    std::vector<ActorId> ordered;
    if (!c.session().is_open()) return ordered;
    const model::Document&  doc = c.document();
    const HierarchyModel&   tree = c.session().hierarchy();
    std::unordered_map<u32, bool> wanted;
    for (ActorId id : ids) wanted[static_cast<u32>(id)] = true;
    std::vector<u32> stack(tree.roots().rbegin(), tree.roots().rend());
    while (!stack.empty() && ordered.size() < wanted.size()) {
        const u32 at = stack.back();
        stack.pop_back();
        if (at >= doc.actors.size()) continue;
        if (auto w = wanted.find(static_cast<u32>(doc.actors[at].id)); w != wanted.end() && w->second) {
            ordered.push_back(doc.actors[at].id);
            w->second = false;
        }
        const std::span<const u32> kids = tree.children(at);
        stack.insert(stack.end(), kids.rbegin(), kids.rend());
    }
    return ordered;
}

std::vector<std::pair<ActorId, std::string>> numbered_names(const EditorController& c, std::span<const ActorId> ids,
                                                            std::string_view pattern, u32 start) {
    const std::size_t hash_at  = pattern.find('#');
    const std::size_t hash_end = hash_at == std::string_view::npos ? hash_at : pattern.find_first_not_of('#', hash_at);
    const std::size_t width    = hash_at == std::string_view::npos ? 0 : (hash_end == std::string_view::npos ? pattern.size() : hash_end) - hash_at;
    std::vector<std::pair<ActorId, std::string>> out;
    u32 n = start;
    for (ActorId id : in_scene_order(c, ids)) {
        std::string number = std::to_string(n++);
        if (number.size() < width) number.insert(0, width - number.size(), '0');
        std::string name = hash_at == std::string_view::npos
                               ? std::string(pattern) + " " + number
                               : std::string(pattern.substr(0, hash_at)) + number + std::string(pattern.substr(hash_at + width));
        out.emplace_back(id, std::move(name));
    }
    return out;
}

}  // namespace echo::ui
