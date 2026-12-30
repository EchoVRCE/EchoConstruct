#include <ui/view_hide.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <ostream>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <ui/controller.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/stream_sinks.hpp>

namespace echo::ui {
namespace {

u32 key(ActorId id) noexcept { return static_cast<u32>(id); }

PivotMode& pivot_slot(const EditorController& c) {
    static std::unordered_map<const EditorController*, PivotMode> modes;
    return modes[&c];
}

// The actors marked in `chosen` (per actor index), in document order.
SelectOutcome outcome_of(const EditorController& c, const std::vector<u8>& chosen) {
    const ActorVisibility& v = c.visibility();
    const auto&            actors = c.document().actors;
    SelectOutcome          out;
    for (std::size_t i = 0; i < actors.size(); ++i) {
        if (chosen[i] == 0) continue;
        const u32 id = key(actors[i].id);
        if (v.hidden_tree.contains(id)) ++out.hidden;
        else if (v.locked.contains(id) && !g_mutant_inverse_keeps_locked) ++out.locked;
        else out.ids.push_back(actors[i].id);
    }
    return out;
}

void changed(EditorController& c) {
    ++c.visibility().generation;
    refresh_hidden_tree(c);
    save_view_state(c);
}

struct SetChange {
    std::unordered_set<u32> ActorVisibility::* set{};
    std::vector<u32>                           added, removed;
};

std::vector<SetChange> changes_between(const ActorVisibility& before, const ActorVisibility& after) {
    std::vector<SetChange> out;
    for (const auto set : {&ActorVisibility::hidden, &ActorVisibility::isolated, &ActorVisibility::locked, &ActorVisibility::hidden_lights,
                           &ActorVisibility::locked_lights}) {
        SetChange change{set, {}, {}};
        for (u32 id : after.*set)
            if (!(before.*set).contains(id)) change.added.push_back(id);
        for (u32 id : before.*set)
            if (!(after.*set).contains(id)) change.removed.push_back(id);
        if (!change.added.empty() || !change.removed.empty()) out.push_back(std::move(change));
    }
    return out;
}

// Runs `edit` on the view state as one undo step.
template <class Edit>
void view_step(EditorController& c, std::string label, Edit&& edit) {
    const ActorVisibility before = c.visibility();
    edit(c.visibility());
    std::vector<SetChange> changes = changes_between(before, c.visibility());
    // While a job holds the map no step can be made, and hiding still has to work.
    if (changes.empty() || !c.session().is_open() || c.edit_locked()) return changed(c);
    (void)c.push_side_edit(std::move(label), [&c, changes = std::move(changes)](bool after) {
        for (const SetChange& change : changes) {
            std::unordered_set<u32>& set = c.visibility().*change.set;
            for (u32 id : after ? change.removed : change.added) set.erase(id);
            for (u32 id : after ? change.added : change.removed) set.insert(id);
        }
        changed(c);
    });
}

void mark(std::unordered_set<u32>& set, u32 id, bool on) {
    if (on) set.insert(id);
    else set.erase(id);
}

std::string step_label(const char* verb, std::size_t actors, std::size_t lights) {
    if (actors + lights == 1) return std::string(verb) + (actors == 1 ? " object" : " light");
    return std::string(verb) + " " + std::to_string(actors + lights) + (actors == 0 ? " lights" : " objects");
}

}  // namespace

bool hide_mutant(std::string_view arm) {
    static const std::string armed = [] {
        char        value[64]{};
        std::size_t n = 0;
        return getenv_s(&n, value, sizeof value, "ECHO_HIDE_MUTANT") == 0 && n != 0 ? std::string(value) : std::string();
    }();
    return armed == arm;
}

void set_objects_hidden(EditorController& c, std::span<const ActorId> ids, std::span<const LightId> lights, bool hidden) {
    if (ids.empty() && lights.empty()) return;
    view_step(c, step_label(hidden ? "Hide" : "Show", ids.size(), lights.size()), [&](ActorVisibility& v) {
        for (ActorId id : ids) {
            mark(v.hidden, key(id), hidden);
            if (!hidden) v.isolated.erase(key(id));
        }
        for (LightId id : lights) mark(v.hidden_lights, static_cast<u32>(id), hidden);
    });
    if (hidden && hide_mutant("write-doc")) {
        std::vector<Transform> zero;
        for (ActorId id : ids) {
            const model::Actor* actor = model::find_actor(c.document(), id);
            Transform at = actor != nullptr ? actor->transform : Transform{};
            at.scale = {0.f, 0.f, 0.f};
            zero.push_back(at);
        }
        (void)c.move_actors(ids, zero);
    }
}

void set_objects_locked(EditorController& c, std::span<const ActorId> ids, std::span<const LightId> lights, bool locked) {
    if (ids.empty() && lights.empty()) return;
    view_step(c, step_label(locked ? "Lock" : "Unlock", ids.size(), lights.size()), [&](ActorVisibility& v) {
        for (ActorId id : ids) mark(v.locked, key(id), locked);
        for (LightId id : lights) mark(v.locked_lights, static_cast<u32>(id), locked);
    });
}

void set_actors_hidden(EditorController& c, std::span<const ActorId> ids, bool hidden) { set_objects_hidden(c, ids, {}, hidden); }
void set_actors_locked(EditorController& c, std::span<const ActorId> ids, bool locked) { set_objects_locked(c, ids, {}, locked); }

void isolate_actors(EditorController& c, std::span<const ActorId> keep) {
    const auto&           actors = c.document().actors;
    const HierarchyModel& tree = c.session().hierarchy();
    std::vector<u8>       kept(actors.size(), 0);
    std::vector<u32>      pending;
    for (ActorId id : keep) {
        const u32 index = tree.index_of(id);
        if (index < actors.size()) pending.push_back(index);
    }
    while (!pending.empty()) {
        const u32 at = pending.back();
        pending.pop_back();
        if (kept[at] != 0) continue;
        kept[at] = 1;
        for (u32 child : tree.children(at)) {
            if (child < actors.size()) pending.push_back(child);
        }
    }
    view_step(c, "Hide everything else", [&](ActorVisibility& v) {
        v.isolated.clear();
        for (std::size_t i = 0; i < actors.size(); ++i) {
            if (kept[i] == 0) v.isolated.insert(key(actors[i].id));
        }
    });
}

void leave_isolate(EditorController& c) {
    view_step(c, "Show everything else", [](ActorVisibility& v) {
        v.isolated.clear();
        if (hide_mutant("isolate-forgets")) v.hidden.clear();
    });
}

bool isolating(const EditorController& c) noexcept { return !c.visibility().isolated.empty(); }

void show_all_actors(EditorController& c) {
    view_step(c, "Show everything", [](ActorVisibility& v) {
        v.hidden.clear();
        v.isolated.clear();
        v.hidden_lights.clear();
    });
}

void refresh_hidden_tree(EditorController& c) {
    ActorVisibility& v = c.visibility();
    std::unordered_set<u32> next;
    if (c.session().is_open()) {
        const auto&           actors = c.document().actors;
        const HierarchyModel& tree = c.session().hierarchy();
        std::vector<u32>      pending;
        for (u32 id : v.hidden) {
            const u32 index = tree.index_of(static_cast<ActorId>(id));
            if (index < actors.size()) pending.push_back(index);
        }
        while (!pending.empty()) {
            const u32 at = pending.back();
            pending.pop_back();
            if (!next.insert(key(actors[at].id)).second) continue;
            for (u32 child : tree.children(at)) {
                if (child < actors.size()) pending.push_back(child);
            }
        }
        for (u32 id : v.isolated) {
            if (tree.index_of(static_cast<ActorId>(id)) < actors.size()) next.insert(id);
        }
    }
    if (next != v.hidden_tree) {
        v.hidden_tree = std::move(next);
        ++v.generation;
    }
}

u32 hidden_actor_count(const EditorController& c) noexcept { return static_cast<u32>(c.visibility().hidden_tree.size()); }

u32 locked_actor_count(const EditorController& c) noexcept {
    if (!c.session().is_open()) return 0;
    const HierarchyModel& tree = c.session().hierarchy();
    const std::size_t     actors = c.document().actors.size();
    u32                   count = 0;
    for (u32 id : c.visibility().locked) count += tree.index_of(static_cast<ActorId>(id)) < actors ? 1u : 0u;
    return count;
}

SelectOutcome selectable_actors(const EditorController& c, std::span<const ActorId> ids) {
    if (!c.session().is_open()) return {};
    const HierarchyModel& tree = c.session().hierarchy();
    std::vector<u8>       chosen(c.document().actors.size(), 0);
    for (ActorId id : ids) {
        if (const u32 index = tree.index_of(id); index < chosen.size()) chosen[index] = 1;
    }
    return outcome_of(c, chosen);
}

SelectOutcome inverse_selection(const EditorController& c) {
    if (!c.session().is_open()) return {};
    const auto&     actors = c.document().actors;
    std::vector<u8> chosen(actors.size(), 0);
    for (std::size_t i = 0; i < actors.size(); ++i) chosen[i] = c.selection().contains(actors[i].id) ? 0 : 1;
    return outcome_of(c, chosen);
}

SelectOutcome children_of_selection(const EditorController& c) {
    if (!c.session().is_open()) return {};
    const HierarchyModel& tree = c.session().hierarchy();
    std::vector<u8>       chosen(c.document().actors.size(), 0);
    for (ActorId id : c.selection().actors()) {
        const u32 index = tree.index_of(id);
        if (index >= chosen.size()) continue;
        for (u32 child : tree.children(index)) {
            if (child < chosen.size()) chosen[child] = 1;
        }
    }
    return outcome_of(c, chosen);
}

SelectOutcome parents_of_selection(const EditorController& c) {
    if (!c.session().is_open()) return {};
    const HierarchyModel& tree = c.session().hierarchy();
    const auto&           actors = c.document().actors;
    std::vector<u8>       chosen(actors.size(), 0);
    for (ActorId id : c.selection().actors()) {
        const u32 index = tree.index_of(id);
        if (index >= actors.size() || !actors[index].parent) continue;
        if (const u32 parent = tree.index_of(*actors[index].parent); parent < chosen.size()) chosen[parent] = 1;
    }
    return outcome_of(c, chosen);
}

std::string select_outcome_text(const SelectOutcome& o) {
    std::string text = "Selected " + std::to_string(o.ids.size()) + (o.ids.size() == 1 ? " object." : " objects.");
    if (o.hidden == 0 && o.locked == 0) return text;
    text += " Left out ";
    if (o.hidden != 0) text += std::to_string(o.hidden) + " hidden";
    if (o.hidden != 0 && o.locked != 0) text += " and ";
    if (o.locked != 0) text += std::to_string(o.locked) + " locked";
    return text + ".";
}

std::optional<PivotMode> pivot_mode_of(std::string_view key_text) noexcept {
    for (std::size_t i = 0; i < kPivotModeNames.size(); ++i) {
        if (kPivotModeNames[i].key == key_text) return static_cast<PivotMode>(i);
    }
    return std::nullopt;
}

PivotMode pivot_mode(const EditorController& c) noexcept { return pivot_slot(c); }

void set_pivot_mode(EditorController& c, PivotMode mode) {
    if (pivot_slot(c) == mode) return;
    pivot_slot(c) = mode;
    save_view_state(c);
}

Vec3 pivot_point(PivotMode mode, Vec3 last, const Aabb& extent) noexcept {
    if (g_mutant_pivot_ignores_mode || mode == PivotMode::LastSelected || mode == PivotMode::EachOrigin) return last;
    const Vec3 centre{(extent.lo.x + extent.hi.x) * 0.5f, (extent.lo.y + extent.hi.y) * 0.5f, (extent.lo.z + extent.hi.z) * 0.5f};
    return mode == PivotMode::BottomCentre ? Vec3{centre.x, extent.lo.y, centre.z} : centre;
}

Trs pivoted_transform(PivotMode mode, const Trs& handle_start, const Trs& handle_now, const Trs& object_start) noexcept {
    if (mode != PivotMode::EachOrigin || g_mutant_pivot_ignores_mode) return follow_transform(handle_start, handle_now, object_start);
    Trs from = handle_start, to = handle_now;
    from.pos = object_start.pos;
    to.pos = {object_start.pos.x + handle_now.pos.x - handle_start.pos.x, object_start.pos.y + handle_now.pos.y - handle_start.pos.y,
              object_start.pos.z + handle_now.pos.z - handle_start.pos.z};
    return follow_transform(from, to, object_start);
}

std::filesystem::path view_state_path(const std::filesystem::path& project) {
    std::filesystem::path path = project;
    path += ".viewstate";
    return path;
}

namespace {
std::vector<std::pair<u64, const char*>> view_state_rows(const model::Document& doc, const ActorVisibility& v) {
    std::vector<std::pair<u64, const char*>> rows;
    for (const model::Actor& actor : doc.actors) {
        const u64 nodeid = static_cast<u64>(actor.nodeid);
        if (nodeid == 0) continue;
        if (v.hidden.contains(key(actor.id))) rows.push_back({nodeid, "hidden"});
        if (v.isolated.contains(key(actor.id))) rows.push_back({nodeid, "isolated"});
        if (v.locked.contains(key(actor.id))) rows.push_back({nodeid, "locked"});
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first < b.first : std::string_view(a.second) < std::string_view(b.second);
    });
    return rows;
}

void write_rows(std::ostream& out, std::span<const std::pair<u64, const char*>> rows) {
    for (const auto& [nodeid, what] : rows) out << what << '\t' << foundation::HexKey(nodeid, foundation::k0xHex16Up) << '\n';
}
}  // namespace

void write_view_state(std::ostream& out, const model::Document& doc, const ActorVisibility& v) {
    write_rows(out, view_state_rows(doc, v));
    for (const model::SceneLight& light : doc.lights) {
        if (v.hidden_lights.contains(static_cast<u32>(light.id))) out << "lighthidden\t" << light.name << '\n';
        if (v.locked_lights.contains(static_cast<u32>(light.id))) out << "lightlocked\t" << light.name << '\n';
    }
}

void parse_view_state(std::string_view text, const model::Document& doc, ActorVisibility& v) {
    std::unordered_map<u64, ActorId> by_nodeid;
    for (const model::Actor& actor : doc.actors) by_nodeid.emplace(static_cast<u64>(actor.nodeid), actor.id);
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view  line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos) continue;
        if (line.starts_with("light")) {
            const bool hidden = line.substr(0, tab) == "lighthidden";
            const auto light = std::ranges::find(doc.lights, line.substr(tab + 1), &model::SceneLight::name);
            if (light != doc.lights.end()) (hidden ? v.hidden_lights : v.locked_lights).insert(static_cast<u32>(light->id));
            continue;
        }
        const std::string digits(line.substr(tab + 1));
        char*             stop = nullptr;
        const u64         nodeid = std::strtoull(digits.c_str(), &stop, 16);
        if (digits.empty() || *stop != '\0' || nodeid == 0) continue;
        const auto actor = by_nodeid.find(nodeid);
        if (actor == by_nodeid.end()) continue;
        const std::string_view what = line.substr(0, tab);
        if (what == "hidden") v.hidden.insert(key(actor->second));
        else if (what == "isolated") v.isolated.insert(key(actor->second));
        else if (what == "locked") v.locked.insert(key(actor->second));
    }
    ++v.generation;
}

bool save_view_state(const EditorController& c) {
    const std::filesystem::path& project = c.session().project_path();
    if (project.empty() || !c.session().is_open()) return true;
    const std::filesystem::path path = view_state_path(project);
    const PivotMode        mode = pivot_mode(c);
    const ActorVisibility& v = c.visibility();
    if (v.hidden.empty() && v.isolated.empty() && v.locked.empty() && v.hidden_lights.empty() && v.locked_lights.empty()
        && mode == PivotMode::LastSelected) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return !ec;
    }
    // Written aside and renamed over, so a failed write leaves the previous file intact.
    foundation::AtomicTextFile file(path);
    write_view_state(file.out(), c.document(), v);
    if (mode != PivotMode::LastSelected) file.out() << "pivot\t" << kPivotModeNames[static_cast<std::size_t>(mode)].key << '\n';
    return file.commit().ok();
}

void load_view_state(EditorController& c) {
    const std::filesystem::path& project = c.session().project_path();
    if (project.empty() || !c.session().is_open()) return;
    std::ifstream     in(view_state_path(project), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    pivot_slot(c) = PivotMode::LastSelected;
    if (text.empty()) return;
    // An editor from before pivots reads the "pivot" line as a row naming no object and drops it.
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string_view  line = std::string_view(text).substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.starts_with("pivot\t")) pivot_slot(c) = pivot_mode_of(line.substr(6)).value_or(PivotMode::LastSelected);
        at = end + 1;
    }
    parse_view_state(text, c.document(), c.visibility());
    refresh_hidden_tree(c);
}

}  // namespace echo::ui
