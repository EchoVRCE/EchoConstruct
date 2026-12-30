#include <ui/scene_groups.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <ostream>
#include <span>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <ui/gizmo_model.hpp>
#include <ui/view_hide.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/stream_sinks.hpp>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kNameMax = 64;

struct Cache {
    u64                      generation{~0ull};
    u64                      content{~0ull};
    std::vector<u8>          roles;
    std::vector<ActorKind>   kinds;
    std::vector<GizmoKind>   gizmos;
    std::vector<u64>         type_keys;
    bool                     materials_ready{};
    std::vector<u32>         material_offsets;   // actor i draws material_list[offsets[i] .. offsets[i + 1])
    std::vector<u64>         material_list;
    std::vector<MaterialUse> uses;
};

struct SetCache {
    u64                  generation{~0ull};
    std::size_t          publishes{~std::size_t{0}};
    u64                  visibility{~0ull};
    u64                  revision{~0ull};
    std::vector<SetView> views;
};

struct State {
    u64                       sets_revision{};   // bumped by every change to a folder
    std::size_t               light_publishes{~std::size_t{0}};   // the edit the folders' light names were last read after
    std::vector<std::string>  notes;             // take_folder_notes
    Status                    written;           // how the last write went
    SetCache                  set_cache;
    u64                       generation{~0ull};
    fs::path                  project;
    SceneProjectData          data;
    std::optional<CameraPose> jump;
    std::optional<CameraPose> camera;
    Cache                     cache;
    bool                      unread{};   // the file is there but could not be read: never written over
};

std::string utf8(const fs::path& p) {
    const std::u8string text = p.u8string();
    return std::string(text.begin(), text.end());
}

std::string clean_name(std::string_view raw) {
    std::string name(raw);
    std::replace_if(name.begin(), name.end(), [](char c) { return c == '\t' || c == '\r' || c == '\n'; }, ' ');
    const std::size_t first = name.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    name = name.substr(first, name.find_last_not_of(' ') - first + 1);
    if (name.size() > kNameMax) name.resize(kNameMax);
    return name;
}

Diagnostic refusal(std::string code, std::string message) { return {Severity::Blocking, std::move(code), std::move(message)}; }

bool has_bookmarks(const SceneProjectData& data) {
    return std::ranges::any_of(data.bookmarks, &CameraBookmark::set);
}

Status write(State& st) {
    if (st.project.empty() || g_mutant_scene_unsaved) return {};
    const fs::path  path = scene_data_path(st.project);
    std::error_code ec;
    if (st.unread) {
        Status status;
        status.add({Severity::Warning, "UI.SCENE.SAVE", "Folders and camera places changed now are not kept: another program held " + utf8(path)
                                                            + " when the map was opened. Open the map again."});
        return status;
    }
    if (st.data.sets.empty() && !has_bookmarks(st.data)) {
        fs::remove(path, ec);
        return {};
    }
    foundation::AtomicTextFile file(path);
    write_scene_data(file.out(), {{}, st.data.sets, st.data.bookmarks});
    Status status;
    if (!file.commit().ok()) {
        status.add({Severity::Warning, "UI.SCENE.SAVE",
                    "Could not keep the folders and saved camera places in " + utf8(path) + ". Check that the folder is writable."});
    }
    return status;
}

// The folders' lights follow a rename: the file knows a light by its name. True when a name changed.
bool read_light_names(const EditorController& c, std::vector<SceneSet>& sets) {
    bool changed = false;
    for (SceneSet& set : sets) {
        for (std::size_t i = 0; i < set.lights.size(); ++i) {
            const auto light = std::ranges::find(c.document().lights, set.lights[i], &model::SceneLight::id);
            if (light == c.document().lights.end() || light->name == set.light_names[i]) continue;   // a deleted one keeps its name
            set.light_names[i] = light->name;
            changed = true;
        }
    }
    return changed;
}

// Groups and sets from before folders become folders; an object that was in several is in all of them.
void fold_older_lists(const EditorController& c, SceneProjectData& data, std::vector<std::string>& notes) {
    const std::size_t     groups = data.groups.size();
    std::vector<SceneSet> folders;
    for (SceneGroup& group : data.groups) {
        std::ranges::sort(group.members);
        folders.push_back({std::move(group.name), 0, std::move(group.members), {}, {}});
    }
    for (SceneSet& set : data.sets) {
        while (std::ranges::any_of(folders, [&](const SceneSet& f) { return f.name == set.name; })) set.name += " 2";
        folders.push_back(std::move(set));
    }
    if (groups != 0) notes.push_back("Groups are now folders in the Scene list, with the same names.");

    const auto&                 lights = c.document().lights;
    std::unordered_set<LightId> taken;
    for (SceneSet& folder : folders) {
        std::vector<std::string> names = std::exchange(folder.light_names, {});
        folder.lights.clear();
        for (std::string& name : names) {
            const auto here = [&](const model::SceneLight& l) { return std::ranges::find(folder.lights, l.id) != folder.lights.end(); };
            // Of two lights with one name the free one comes first; else it is a light that is in several folders.
            auto light = std::ranges::find_if(lights, [&](const model::SceneLight& l) { return l.name == name && !taken.contains(l.id); });
            if (light == lights.end()) light = std::ranges::find_if(lights, [&](const model::SceneLight& l) { return l.name == name && !here(l); });
            if (light == lights.end()) continue;
            taken.insert(light->id);
            folder.lights.push_back(light->id);
            folder.light_names.push_back(std::move(name));
        }
    }
    data.sets = std::move(folders);
}

void mirror_groups(SceneProjectData& data) {
    data.groups.clear();
    for (const SceneSet& set : data.sets) data.groups.push_back({set.name, set.members});
}

SceneProjectData load(EditorController& c, const fs::path& project) {
    if (project.empty() || !c.session().is_open()) return {};
    std::ifstream in(scene_data_path(project), std::ios::binary);
    if (!in) return {};
    std::ostringstream text;
    text << in.rdbuf();
    SceneProjectData data = parse_scene_data(text.str());
    std::unordered_set<u64> live;
    for (const model::Actor& actor : c.document().actors) live.insert(static_cast<u64>(actor.nodeid));
    for (SceneGroup& group : data.groups) std::erase_if(group.members, [&](u64 nodeid) { return !live.contains(nodeid); });
    std::erase_if(data.groups, [](const SceneGroup& g) { return g.members.empty(); });
    for (SceneSet& set : data.sets) std::erase_if(set.members, [&](u64 nodeid) { return !live.contains(nodeid); });
    return data;
}

// Each controller's own state stays on its thread; the table is shared with workers that make a map in the background.
struct States {
    std::mutex                                         busy;
    std::unordered_map<const EditorController*, State> held;
};
States& states() {
    static States all;
    return all;
}

State& held_state(const EditorController& c) {
    const std::lock_guard lock(states().busy);
    return states().held[&c];
}

State& state(EditorController& c) {
    State&          st = held_state(c);
    const u64       generation = c.document_generation();
    const fs::path& project = c.session().project_path();
    if (st.generation != generation) {
        st.generation = generation;
        st.project = project;
        st.data = load(c, project);
        std::error_code ec;
        st.unread = !project.empty() && fs::exists(scene_data_path(project), ec) && !std::ifstream(scene_data_path(project), std::ios::binary);
        st.notes.clear();
        fold_older_lists(c, st.data, st.notes);
        mirror_groups(st.data);
        ++st.sets_revision;
        st.light_publishes = c.counters().publishes;
        st.jump.reset();
    } else if (st.project != project) {
        st.project = project;
        st.unread = false;
        (void)write(st);   // a first save or Save As: the work so far goes with the new file
    }
    if (st.light_publishes != c.counters().publishes) {
        st.light_publishes = c.counters().publishes;
        if (read_light_names(c, st.data.sets)) (void)write(st);
    }
    return st;
}

Cache& cache(EditorController& c) {
    Cache& k = state(c).cache;
    if (k.generation == c.document_generation() && k.content == c.content_revision()) return k;
    k.generation = c.document_generation();
    k.content = c.content_revision();
    k.materials_ready = false;

    const auto& actors = c.document().actors;
    std::unordered_map<u32, u32> index_of;
    index_of.reserve(actors.size());
    for (u32 i = 0; i < actors.size(); ++i) index_of.emplace(static_cast<u32>(actors[i].id), i);
    std::vector<u8> has_children(actors.size(), 0);
    for (const model::Actor& actor : actors) {
        if (!actor.parent) continue;
        if (const auto it = index_of.find(static_cast<u32>(*actor.parent)); it != index_of.end()) has_children[it->second] = 1;
    }

    k.roles.assign(actors.size(), 0);
    k.kinds.assign(actors.size(), ActorKind::Point);
    k.type_keys.assign(actors.size(), 0);
    const std::unordered_map<u64, u64> families = model_families(c.document());
    k.gizmos = gizmo_kinds_of(c.document());
    ActorReader                        reader;
    for (u32 i = 0; i < actors.size(); ++i) {
        const model::Actor& actor = actors[i];
        const ActorKind     kind = reader.kind(actor, has_children[i] != 0);
        const GizmoKind     gizmo = k.gizmos[i];
        const GizmoCategory category = gizmo_category_of(gizmo);
        u8 roles = 0;
        if (kind == ActorKind::Gameplay || kind == ActorKind::Disc || kind == ActorKind::Team
            || category == GizmoCategory::Gameplay || category == GizmoCategory::Volumes) {
            roles |= kRoleGameplay;
        }
        if (category == GizmoCategory::Lights) roles |= kRoleLight;
        if (category == GizmoCategory::Sound) roles |= kRoleSound;
        k.roles[i] = roles;
        k.kinds[i] = kind;
        u64 model = reader.model_asset(actor);
        if (const auto made_from = families.find(model); made_from != families.end()) model = made_from->second;
        k.type_keys[i] = model != 0 ? model ^ (static_cast<u64>(kind) << 58)
                                    : (1ull << 63) | (static_cast<u64>(kind) << 8) | static_cast<u64>(gizmo);
    }
    return k;
}

Cache& materials(EditorController& c) {
    Cache& k = cache(c);
    if (k.materials_ready) return k;
    k.materials_ready = true;
    const auto&          actors = c.document().actors;
    std::vector<ActorId> ids;
    ids.reserve(actors.size());
    for (const model::Actor& actor : actors) ids.push_back(actor.id);
    const auto slots = c.prop_material_slots(ids);
    k.material_offsets.assign(1, 0);
    k.material_list.clear();
    std::unordered_map<u64, u32> counts;
    for (std::size_t i = 0; i < actors.size(); ++i) {
        const std::size_t from = k.material_list.size();
        if (slots.size() == actors.size()) {
            for (const EditorController::PropMaterialSlot& slot : slots[i]) {
                if (slot.material == 0) continue;
                if (std::find(k.material_list.begin() + from, k.material_list.end(), slot.material) != k.material_list.end()) continue;
                k.material_list.push_back(slot.material);
                ++counts[slot.material];
            }
        }
        k.material_offsets.push_back(static_cast<u32>(k.material_list.size()));
    }
    k.uses.clear();
    for (const auto& [material, n] : counts) k.uses.push_back({material, n});
    std::ranges::sort(k.uses, [](const MaterialUse& a, const MaterialUse& b) {
        return a.actors != b.actors ? a.actors > b.actors : a.material < b.material;
    });
    return k;
}

std::span<const u64> materials_of(const Cache& k, u32 actor_index) {
    if (actor_index + 1 >= k.material_offsets.size()) return {};
    return std::span<const u64>(k.material_list).subspan(k.material_offsets[actor_index],
                                                         k.material_offsets[actor_index + 1] - k.material_offsets[actor_index]);
}

template <typename T>
bool parse_number(std::string_view text, T& out, int base = 10) {
    const char* end = text.data() + text.size();
    if constexpr (std::is_floating_point_v<T>) return std::from_chars(text.data(), end, out).ec == std::errc{};
    else return std::from_chars(text.data(), end, out, base).ec == std::errc{};
}

std::vector<std::string_view> split(std::string_view line, char sep) {
    std::vector<std::string_view> cells;
    for (std::size_t from = 0;;) {
        const std::size_t at = line.find(sep, from);
        cells.push_back(line.substr(from, at == std::string_view::npos ? std::string_view::npos : at - from));
        if (at == std::string_view::npos) return cells;
        from = at + 1;
    }
}

Status refused(Diagnostic d) { return Status(std::vector<Diagnostic>{std::move(d)}); }

std::string set_names(const SceneProjectData& data) {
    std::string names;
    for (const SceneSet& set : data.sets) names += (names.empty() ? "" : ", ") + set.name;
    return names;
}

Diagnostic unknown_set(const SceneProjectData& data, std::string_view name) {
    return refusal("UI.SET.UNKNOWN", "There is no folder named " + std::string(name) + "." +
                                         (data.sets.empty() ? " This map has no folders yet." : " The folders are: " + set_names(data) + "."));
}

template <class Sets>
auto* find_set(Sets& sets, std::string_view name) {
    const auto it = std::ranges::find(sets, name, &SceneSet::name);
    return it == sets.end() ? nullptr : &*it;
}

// "Blue base" and "Blue base 2" both give the first free "Blue base N".
std::string next_name(const std::vector<SceneSet>& sets, std::string_view name) {
    std::string_view  stem = name;
    const std::size_t digits = name.find_last_not_of("0123456789");
    if (digits != std::string_view::npos && digits > 0 && digits + 1 < name.size() && name[digits] == ' ') stem = name.substr(0, digits);
    for (std::size_t n = 2;; ++n) {
        std::string candidate = std::string(stem) + " " + std::to_string(n);
        if (find_set(sets, candidate) == nullptr) return candidate;
    }
}

// `leaving` is sorted.
void take_out(std::span<SceneSet> sets, const std::vector<u64>& leaving, std::span<const LightId> lights) {
    for (SceneSet& set : sets) {
        std::erase_if(set.members, [&](u64 nodeid) { return std::ranges::binary_search(leaving, nodeid); });
        std::erase_if(set.lights, [&](LightId id) { return std::ranges::find(lights, id) != lights.end(); });
    }
}

// `joining` is sorted.
void put_in(SceneSet& set, const std::vector<u64>& joining, std::span<const LightId> lights) {
    std::vector<u64> merged;
    std::ranges::set_union(set.members, joining, std::back_inserter(merged));
    set.members = std::move(merged);
    for (LightId id : lights) {
        if (std::ranges::find(set.lights, id) == set.lights.end()) set.lights.push_back(id);
    }
}

Status sets_changed(State& st) {
    ++st.sets_revision;
    mirror_groups(st.data);
    st.written = write(st);
    return st.written;
}

// One undo step: `change` edits a copy of the folders, which then replaces them.
template <class Change>
Status edit_sets(EditorController& c, std::string label, bool join, Change change) {
    const std::vector<SceneSet>& now = state(c).data.sets;
    std::vector<SceneSet>        after = now;
    change(after);
    for (SceneSet& set : after) {
        set.light_names.clear();
        for (LightId id : set.lights) {
            const auto light = std::ranges::find(c.document().lights, id, &model::SceneLight::id);
            set.light_names.push_back(light == c.document().lights.end() ? std::string() : light->name);
        }
    }
    if (after == now) return {};
    const auto   old_sets = std::make_shared<const std::vector<SceneSet>>(now);
    const auto   new_sets = std::make_shared<const std::vector<SceneSet>>(std::move(after));
    const Status pushed = c.push_side_edit(
        std::move(label),
        [&c, old_sets, new_sets](bool redo) {
            State& st = state(c);
            st.data.sets = redo ? *new_sets : *old_sets;
            (void)sets_changed(st);
        },
        join);
    return pushed.ok() ? state(c).written : pushed;
}

std::vector<u64> nodeids_of(const EditorController& c, std::span<const ActorId> ids) {
    std::vector<u64> nodeids;
    for (ActorId id : ids) {
        if (const model::Actor* actor = model::find_actor(c.document(), id); actor != nullptr && static_cast<u64>(actor->nodeid) != 0) {
            nodeids.push_back(static_cast<u64>(actor->nodeid));
        }
    }
    std::ranges::sort(nodeids);
    nodeids.erase(std::unique(nodeids.begin(), nodeids.end()), nodeids.end());
    return nodeids;
}

Status check_slot(std::size_t slot) {
    if (slot < kBookmarkSlots) return {};
    return refused(refusal("UI.BOOKMARK.SLOT", "Camera bookmarks are numbered 1 to 9."));
}

}  // namespace

fs::path scene_data_path(const fs::path& project) {
    fs::path path = project;
    path += ".scene";
    return path;
}

void write_scene_beside(EditorController& c, const fs::path& autosave) {
    State beside = {};
    beside.data = state(c).data;
    beside.project = autosave;
    (void)write(beside);
}

void read_scene_beside(EditorController& c, const fs::path& autosave) {
    State& st = state(c);
    st.data = load(c, autosave);
    fold_older_lists(c, st.data, st.notes);
    mirror_groups(st.data);
    ++st.sets_revision;
}

static void write_members(std::ostream& out, std::span<const u64> members) {
    for (std::size_t i = 0; i < members.size(); ++i) out << (i == 0 ? "" : ",") << foundation::HexKey(members[i]);
}

void write_scene_data(std::ostream& out, const SceneProjectData& data) {
    out << "# EchoConstruct groups and camera bookmarks. Editor-side: never exported.\n";
    for (const SceneGroup& group : data.groups) {
        out << "group\t" << group.name << '\t';
        write_members(out, group.members);
        out << '\n';
    }
    // Editors from before sets skip a line they do not know, so the file still opens there.
    for (const SceneSet& set : data.sets) {
        out << "set\t" << set.name << '\t' << kSetColours[set.colour] << '\t';
        write_members(out, set.members);
        out << '\n';
        if (set.light_names.empty()) continue;
        out << "setlights\t" << set.name;
        for (const std::string& light : set.light_names) out << '\t' << light;
        out << '\n';
    }
    for (std::size_t slot = 0; slot < data.bookmarks.size(); ++slot) {
        const CameraBookmark& b = data.bookmarks[slot];
        if (!b.set) continue;
        out << std::format("bookmark\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", slot + 1, b.name, b.pose.eye.x, b.pose.eye.y, b.pose.eye.z,
                           b.pose.yaw, b.pose.pitch, b.pose.speed);
    }
}

SceneProjectData parse_scene_data(std::string_view text) {
    SceneProjectData data;
    for (std::string_view line : split(text, '\n')) {
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::vector<std::string_view> cells = split(line, '\t');
        if (cells[0] == "group" && cells.size() == 3) {
            SceneGroup group{clean_name(cells[1]), {}};
            for (std::string_view hex : split(cells[2], ',')) {
                u64 nodeid = 0;
                if (parse_number(hex, nodeid, 16) && nodeid != 0) group.members.push_back(nodeid);
            }
            const bool taken = std::ranges::any_of(data.groups, [&](const SceneGroup& g) { return g.name == group.name; });
            if (!group.name.empty() && !group.members.empty() && !taken) data.groups.push_back(std::move(group));
        } else if (cells[0] == "set" && cells.size() == 4) {
            SceneSet set{clean_name(cells[1]), 0, {}, {}, {}};
            const auto colour = std::ranges::find(kSetColours, cells[2]);
            if (colour != kSetColours.end()) set.colour = static_cast<u8>(colour - kSetColours.begin());
            for (std::string_view hex : split(cells[3], ',')) {
                u64 nodeid = 0;
                if (parse_number(hex, nodeid, 16) && nodeid != 0) set.members.push_back(nodeid);
            }
            std::ranges::sort(set.members);
            set.members.erase(std::unique(set.members.begin(), set.members.end()), set.members.end());
            const bool taken = std::ranges::any_of(data.sets, [&](const SceneSet& s) { return s.name == set.name; });
            if (!set.name.empty() && !taken) data.sets.push_back(std::move(set));
        } else if (cells[0] == "setlights" && cells.size() > 2) {
            if (SceneSet* const set = find_set(data.sets, clean_name(cells[1]))) set->light_names.assign(cells.begin() + 2, cells.end());
        } else if (cells[0] == "bookmark" && cells.size() == 9) {
            std::size_t slot = 0;
            CameraPose  pose;
            const bool  ok = parse_number(cells[1], slot) && slot >= 1 && slot <= kBookmarkSlots && parse_number(cells[3], pose.eye.x)
                            && parse_number(cells[4], pose.eye.y) && parse_number(cells[5], pose.eye.z) && parse_number(cells[6], pose.yaw)
                            && parse_number(cells[7], pose.pitch) && parse_number(cells[8], pose.speed);
            if (ok) data.bookmarks[slot - 1] = {clean_name(cells[2]), pose, true};
        }
    }
    return data;
}

const SceneProjectData& scene_data(EditorController& c) { return state(c).data; }

void forget_scene_data(const EditorController& c) {
    const std::lock_guard lock(states().busy);
    states().held.erase(&c);
}

// The assistant's group ops and reads: its groups are the folders.
Result<std::string> make_group(EditorController& c, std::span<const ActorId> ids, std::string_view name) {
    if (nodeids_of(c, ids).empty()) return std::vector<Diagnostic>{refusal("UI.GROUP.EMPTY", "Select the objects to group first.")};
    return make_folder(c, ids, {}, name);
}
Status               remove_group(EditorController& c, std::string_view name) { return remove_set(c, name); }
std::vector<ActorId> group_members(EditorController& c, std::string_view name) { return set_members(c, name); }
std::string          group_of(EditorController& c, ActorId id) { return folder_of(c, id); }

std::string folder_of(EditorController& c, ActorId id) {
    const model::Actor* actor = model::find_actor(c.document(), id);
    if (actor == nullptr) return {};
    for (const SceneSet& set : state(c).data.sets) {
        if (std::ranges::binary_search(set.members, static_cast<u64>(actor->nodeid))) return set.name;
    }
    return {};
}

std::string folder_of(EditorController& c, LightId id) {
    for (const SceneSet& set : state(c).data.sets) {
        if (std::ranges::find(set.lights, id) != set.lights.end()) return set.name;
    }
    return {};
}

u64 folders_revision(EditorController& c) { return state(c).sets_revision; }

std::vector<std::string> take_folder_notes(EditorController& c) { return std::exchange(state(c).notes, {}); }

std::span<const SetView> scene_sets(EditorController& c) {
    State&    st = state(c);
    SetCache& k = st.set_cache;
    if (k.generation == c.document_generation() && k.publishes == c.counters().publishes && k.visibility == c.visibility().generation
        && k.revision == st.sets_revision) {
        return k.views;
    }
    k.generation = c.document_generation();
    k.publishes = c.counters().publishes;
    k.visibility = c.visibility().generation;
    k.revision = st.sets_revision;
    k.views.clear();
    if (st.data.sets.empty()) return k.views;
    std::unordered_map<u64, u32> live;
    for (const model::Actor& actor : c.document().actors) live.emplace(static_cast<u64>(actor.nodeid), static_cast<u32>(actor.id));
    const ActorVisibility& v = c.visibility();
    for (const SceneSet& set : st.data.sets) {
        SetView view{set.name, set.colour, 0, false, true};
        for (u64 nodeid : set.members) {
            const auto actor = live.find(nodeid);
            if (actor == live.end()) continue;
            ++view.members;
            view.shown = view.shown || !v.hidden.contains(actor->second);
            view.locked = view.locked && v.locked.contains(actor->second);
        }
        std::size_t lights = 0;
        for (LightId id : set.lights) {
            if (std::ranges::find(c.document().lights, id, &model::SceneLight::id) == c.document().lights.end()) continue;
            ++lights;
            view.shown = view.shown || !v.hidden_lights.contains(static_cast<u32>(id));
            view.locked = view.locked && v.locked_lights.contains(static_cast<u32>(id));
        }
        if (view.members + lights == 0) view.shown = true, view.locked = false;
        k.views.push_back(std::move(view));
    }
    return k.views;
}

Result<std::string> make_set(EditorController& c, std::span<const ActorId> ids, std::string_view name) { return make_folder(c, ids, {}, name); }

Result<std::string> make_folder(EditorController& c, std::span<const ActorId> ids, std::span<const LightId> lights, std::string_view name, bool join) {
    const State& st = state(c);
    std::string  chosen = clean_name(name);
    if (!chosen.empty() && !join && find_set(st.data.sets, chosen) != nullptr) {
        return std::vector<Diagnostic>{refusal("UI.SET.NAME_TAKEN", "There is already a folder named " + chosen + ". Pick another name.")};
    }
    const std::string stem = chosen.empty() ? "Folder" : chosen;   // a second "Goal set" placed is "Goal set 2"
    for (std::size_t n = chosen.empty() ? 1 : 2; chosen.empty() || find_set(st.data.sets, chosen) != nullptr; ++n) chosen = stem + " " + std::to_string(n);
    const std::vector<u64> joining = nodeids_of(c, ids);
    const Status made = edit_sets(c, "New folder", join, [&](std::vector<SceneSet>& sets) {
        take_out(sets, joining, lights);
        sets.push_back({chosen, kPlainSetColour, joining, {}, {lights.begin(), lights.end()}});
    });
    if (!made.ok()) return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
    Result<std::string> result(chosen);
    for (const Diagnostic& d : made.diagnostics()) result.add(d);
    return result;
}

Status add_folders(EditorController& c, std::vector<SceneSet> added) {
    return edit_sets(c, {}, true, [&](std::vector<SceneSet>& sets) {
        for (SceneSet& folder : added) {
            std::ranges::sort(folder.members);
            take_out(sets, folder.members, folder.lights);
            if (find_set(sets, folder.name) != nullptr) folder.name = next_name(sets, folder.name);
            sets.push_back(std::move(folder));
        }
    });
}

Status move_to_folder(EditorController& c, std::string_view folder, std::span<const ActorId> ids, std::span<const LightId> lights, bool join) {
    const std::string name(folder);
    if (!name.empty() && find_set(state(c).data.sets, name) == nullptr) return refused(unknown_set(state(c).data, name));
    const std::vector<u64> moving = nodeids_of(c, ids);
    return edit_sets(c, name.empty() ? "Take out of folder" : "Move to folder", join, [&](std::vector<SceneSet>& sets) {
        SceneSet* const into = name.empty() ? nullptr : find_set(sets, name);
        // What is there already keeps its place, so moving it again changes nothing.
        for (SceneSet& set : sets) {
            if (&set != into) take_out(std::span<SceneSet>(&set, 1), moving, lights);
        }
        if (into != nullptr) put_in(*into, moving, lights);
    });
}

Status add_to_folder(EditorController& c, std::string_view folder, std::span<const ActorId> ids, std::span<const LightId> lights) {
    const std::string name(folder);
    if (find_set(state(c).data.sets, name) == nullptr) return refused(unknown_set(state(c).data, name));
    const std::vector<u64> joining = nodeids_of(c, ids);
    return edit_sets(c, "Put in folder", false, [&](std::vector<SceneSet>& sets) { put_in(*find_set(sets, name), joining, lights); });
}

Status take_from_folder(EditorController& c, std::string_view folder, std::span<const ActorId> ids, std::span<const LightId> lights) {
    const std::string name(folder);
    if (find_set(state(c).data.sets, name) == nullptr) return refused(unknown_set(state(c).data, name));
    const std::vector<u64> leaving = nodeids_of(c, ids);
    return edit_sets(c, "Take out of folder", false,
                     [&](std::vector<SceneSet>& sets) { take_out(std::span<SceneSet>(find_set(sets, name), 1), leaving, lights); });
}

Status file_copies(EditorController& c, std::span<const ActorId> originals, std::span<const ActorId> copies,
                   std::span<const LightId> light_originals, std::span<const LightId> light_copies) {
    const std::vector<SceneSet>& now = state(c).data.sets;
    if (now.empty()) return {};
    std::unordered_map<u64, std::vector<std::size_t>>     folders_of_node;
    std::unordered_map<LightId, std::vector<std::size_t>> folders_of_light;
    for (std::size_t i = 0; i < now.size(); ++i) {
        for (u64 nodeid : now[i].members) folders_of_node[nodeid].push_back(i);
        for (LightId light : now[i].lights) folders_of_light[light].push_back(i);
    }
    const auto folders_in = [](const auto& map, const auto& key) {
        const auto found = map.find(key);
        return found == map.end() ? std::span<const std::size_t>() : std::span<const std::size_t>(found->second);
    };
    std::unordered_map<u32, u64> nodeid_of;
    std::unordered_set<u64>      live_nodes;
    for (const model::Actor& actor : c.document().actors) {
        nodeid_of.emplace(static_cast<u32>(actor.id), static_cast<u64>(actor.nodeid));
        live_nodes.insert(static_cast<u64>(actor.nodeid));
    }
    std::vector<std::vector<u64>>     joining(now.size());
    std::vector<std::vector<LightId>> joining_lights(now.size());
    std::vector<std::size_t>          copied(now.size());   // how many of each folder's own were copied
    std::vector<std::size_t>          own(now.size());
    for (const auto& [node, folders] : folders_of_node) {
        if (!live_nodes.contains(node)) continue;
        for (std::size_t at : folders) ++own[at];
    }
    for (const model::SceneLight& light : c.document().lights) {
        for (std::size_t at : folders_in(folders_of_light, light.id)) ++own[at];
    }
    for (ActorId id : originals) {
        const auto node = nodeid_of.find(static_cast<u32>(id));
        if (node == nodeid_of.end()) continue;
        for (std::size_t at : folders_in(folders_of_node, node->second)) ++copied[at];
    }
    for (LightId id : light_originals) {
        for (std::size_t at : folders_in(folders_of_light, id)) ++copied[at];
    }
    for (std::size_t i = 0; i < copies.size() && !originals.empty(); ++i) {
        const auto original = nodeid_of.find(static_cast<u32>(originals[i % originals.size()]));
        const auto copy = nodeid_of.find(static_cast<u32>(copies[i]));
        if (original == nodeid_of.end() || copy == nodeid_of.end()) continue;
        for (std::size_t at : folders_in(folders_of_node, original->second)) joining[at].push_back(copy->second);
    }
    for (std::size_t i = 0; i < light_copies.size() && !light_originals.empty(); ++i) {
        for (std::size_t at : folders_in(folders_of_light, light_originals[i % light_originals.size()])) joining_lights[at].push_back(light_copies[i]);
    }
    return edit_sets(c, {}, true, [&](std::vector<SceneSet>& sets) {
        for (std::size_t i = 0; i < joining.size(); ++i) {
            if (joining[i].empty() && joining_lights[i].empty()) continue;
            std::ranges::sort(joining[i]);
            if (copied[i] < own[i]) {
                put_in(sets[i], joining[i], joining_lights[i]);
                continue;
            }
            // All of it was copied: the copies are a folder of their own, "Blue base 2".
            SceneSet second{next_name(sets, sets[i].name), sets[i].colour, {}, {}, {}};
            put_in(second, joining[i], joining_lights[i]);
            sets.push_back(std::move(second));
        }
    });
}

Status remove_set(EditorController& c, std::string_view name) {
    const std::string gone(name);
    if (find_set(state(c).data.sets, gone) == nullptr) return refused(unknown_set(state(c).data, gone));
    return edit_sets(c, "Remove folder", false, [&](std::vector<SceneSet>& sets) { std::erase_if(sets, [&](const SceneSet& s) { return s.name == gone; }); });
}

Status rename_set(EditorController& c, std::string_view name, std::string_view to) {
    const State&      st = state(c);
    const std::string from(name);
    const std::string chosen = clean_name(to);
    if (find_set(st.data.sets, from) == nullptr) return refused(unknown_set(st.data, from));
    if (chosen.empty()) return refused(refusal("UI.SET.NAME", "Type a name for the folder."));
    if (chosen == from) return {};
    if (find_set(st.data.sets, chosen) != nullptr) return refused(refusal("UI.SET.NAME_TAKEN", "There is already a folder named " + chosen + ". Pick another name."));
    return edit_sets(c, "Rename folder", false, [&](std::vector<SceneSet>& sets) { find_set(sets, from)->name = chosen; });
}

Status set_set_colour(EditorController& c, std::string_view name, u8 colour) {
    const std::string which(name);
    if (find_set(state(c).data.sets, which) == nullptr) return refused(unknown_set(state(c).data, which));
    return edit_sets(c, "Folder colour", false, [&](std::vector<SceneSet>& sets) { find_set(sets, which)->colour = static_cast<u8>(colour % kSetColours.size()); });
}

Status add_to_set(EditorController& c, std::string_view name, std::span<const ActorId> ids) {
    return add_to_folder(c, name, ids, {});
}

Status remove_from_set(EditorController& c, std::string_view name, std::span<const ActorId> ids) { return take_from_folder(c, name, ids, {}); }

std::vector<ActorId> set_members(EditorController& c, std::string_view name) {
    State&    st = state(c);
    SceneSet* set = find_set(st.data.sets, name);
    if (set == nullptr) return {};
    std::vector<ActorId> ids;
    std::vector<u64>     live;
    for (const model::Actor& actor : c.document().actors) {
        if (!std::ranges::binary_search(set->members, static_cast<u64>(actor.nodeid))) continue;
        ids.push_back(actor.id);
        live.push_back(static_cast<u64>(actor.nodeid));
    }
    if (g_mutant_sets_lost_on_undo && live.size() != set->members.size()) {
        std::ranges::sort(live);
        set->members = std::move(live);
        (void)sets_changed(st);
    }
    return ids;
}

std::vector<ActorId> set_mates(EditorController& c, std::span<const ActorId> ids) {
    const State&           st = state(c);
    const std::vector<u64> chosen = nodeids_of(c, ids);
    std::vector<u64>       mates;
    for (const SceneSet& set : st.data.sets) {
        const bool shares = std::ranges::any_of(chosen, [&](u64 nodeid) { return std::ranges::binary_search(set.members, nodeid); });
        if (shares) mates.insert(mates.end(), set.members.begin(), set.members.end());
    }
    std::ranges::sort(mates);
    std::vector<ActorId> out;
    if (mates.empty()) return out;
    for (const model::Actor& actor : c.document().actors) {
        if (std::ranges::binary_search(mates, static_cast<u64>(actor.nodeid))) out.push_back(actor.id);
    }
    return out;
}

Status show_set(EditorController& c, std::string_view name, bool shown) {
    const SceneSet* const set = find_set(state(c).data.sets, name);
    if (set == nullptr) return refused(unknown_set(state(c).data, name));
    set_objects_hidden(c, set_members(c, name), set->lights, !shown);
    return {};
}

Status lock_set(EditorController& c, std::string_view name, bool locked) {
    const SceneSet* const set = find_set(state(c).data.sets, name);
    if (set == nullptr) return refused(unknown_set(state(c).data, name));
    set_objects_locked(c, set_members(c, name), set->lights, locked);
    return {};
}

Status set_bookmark(EditorController& c, std::size_t slot, const CameraPose& pose, std::string_view name) {
    if (Status bad = check_slot(slot); !bad.ok()) return bad;
    State&          st = state(c);
    CameraBookmark& b = st.data.bookmarks[slot];
    std::string     chosen = clean_name(name);
    if (chosen.empty()) chosen = b.set && !b.name.empty() ? b.name : "View " + std::to_string(slot + 1);
    b = {std::move(chosen), pose, true};
    return write(st);
}

Status rename_bookmark(EditorController& c, std::size_t slot, std::string_view name) {
    if (Status bad = check_slot(slot); !bad.ok()) return bad;
    State& st = state(c);
    if (!st.data.bookmarks[slot].set) {
        return refused(refusal("UI.BOOKMARK.EMPTY", std::format("Bookmark {} is empty. Save a view to it first (Ctrl+{}).", slot + 1, slot + 1)));
    }
    std::string chosen = clean_name(name);
    if (chosen.empty()) return refused(refusal("UI.BOOKMARK.NAME", "Type a name for the bookmark."));
    st.data.bookmarks[slot].name = std::move(chosen);
    return write(st);
}

Status request_bookmark_jump(EditorController& c, std::size_t slot) {
    if (Status bad = check_slot(slot); !bad.ok()) return bad;
    State& st = state(c);
    if (!st.data.bookmarks[slot].set) {
        return refused(refusal("UI.BOOKMARK.EMPTY", std::format("Bookmark {} is empty. Save a view to it first (Ctrl+{}).", slot + 1, slot + 1)));
    }
    st.jump = st.data.bookmarks[slot].pose;
    return {};
}

Status request_camera_pose(EditorController& c, const CameraPose& pose) {
    state(c).jump = pose;
    return {};
}

std::optional<CameraPose> take_camera_jump(EditorController& c) { return std::exchange(state(c).jump, std::nullopt); }
void                      note_viewport_camera(EditorController& c, const CameraPose& pose) { state(c).camera = pose; }
std::optional<CameraPose> viewport_camera(EditorController& c) { return state(c).camera; }

std::span<const u8> scene_roles(EditorController& c) { return cache(c).roles; }
std::span<const GizmoKind> scene_gizmos(EditorController& c) { return cache(c).gizmos; }

std::span<const MaterialUse> level_materials(EditorController& c) { return materials(c).uses; }

bool actor_uses_material(EditorController& c, u32 actor_index, u64 material) {
    const std::span<const u64> used = materials_of(materials(c), actor_index);
    return std::ranges::find(used, material) != used.end();
}

std::vector<ActorId> similar_actors(EditorController& c, std::span<const ActorId> of, SimilarBy by) {
    const auto&                  actors = c.document().actors;
    std::unordered_set<u32>      chosen;
    for (ActorId id : of) chosen.insert(static_cast<u32>(id));
    std::vector<ActorId>         out;
    if (chosen.empty()) return out;
    const Cache& k = by == SimilarBy::Material ? materials(c) : cache(c);
    std::unordered_set<u64> wanted;
    for (u32 i = 0; i < actors.size(); ++i) {
        if (!chosen.contains(static_cast<u32>(actors[i].id))) continue;
        if (by == SimilarBy::Type) wanted.insert(k.type_keys[i]);
        else for (u64 material : materials_of(k, i)) wanted.insert(material);
    }
    for (u32 i = 0; i < actors.size(); ++i) {
        const bool match = by == SimilarBy::Type ? wanted.contains(k.type_keys[i])
                                                 : std::ranges::any_of(materials_of(k, i), [&](u64 m) { return wanted.contains(m); });
        if (match) out.push_back(actors[i].id);
    }
    return out;
}

std::vector<ActorId> find_actors(EditorController& c, const SceneQuery& query) {
    const Cache& k = query.material != 0 ? materials(c) : cache(c);
    const auto&  actors = c.document().actors;
    std::vector<ActorId> out;
    for (u32 i = 0; i < actors.size(); ++i) {
        if (query.roles != 0 && (k.roles[i] & query.roles) == 0) continue;
        if (query.kind && k.kinds[i] != *query.kind) continue;
        if (query.material != 0 && std::ranges::find(materials_of(k, i), query.material) == materials_of(k, i).end()) continue;
        out.push_back(actors[i].id);
    }
    return out;
}

}  // namespace echo::ui
