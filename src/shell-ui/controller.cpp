#include "material_sidecar.hpp"
#include "publish_once.hpp"
#include <ui/clipboard_data.hpp>
#include <ui/own_piece.hpp>
#include <ui/finding_text.hpp>
#include <cmath>
#include <echo/persistence/minted_name.hpp>
#include <echo/foundation/work_counters.hpp>
#include <array>
#include <cstdlib>
#include <tuple>
#include <functional>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/material_api.hpp>
#include <ui/quest_library.hpp>
#include <optional>
#include <variant>
#include <ui/gamemode_build.hpp>
#include <ui/gated_insert.hpp>
#include <ui/script_instances.hpp>
#include <ui/place_tools.hpp>
#include <ui/gamemode_parts.hpp>
#include <ui/gamemode_presets.hpp>
#include <ui/audio_parts.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/names.hpp>
#include <ui/play_job.hpp>
#include <ui/script_export.hpp>
#include <ui/sound_banks.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/quest/quest_wwise_ids.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/codecs/wwise_bank_write.hpp>
#include <ui/particle_parts.hpp>
#include <ui/handle_math.hpp>
#include <ui/particle_place.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/distribution/play.hpp>
#include <fstream>
#include <sstream>
#include <ui/agent_keys_sidecar.hpp>
#include <ui/controller.hpp>
#include <ui/screen_edits.hpp>
#include <ui/door_opening.hpp>
#include <ui/map_builder.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/game_rules.hpp>
#include <ui/gamemode_checks.hpp>
#include <echo/bakes/probe_set.hpp>
#include <echo/bakes/rest_colour.hpp>
#include <echo/bakes/script_colour_pick.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <map>
#include <set>
#include <unordered_map>

#include <echo/foundation/keys.hpp>
#include <echo/importers/carry.hpp>
#include <echo/importers/mesh/interchange.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/preflight.hpp>
#include <ui/object_ref.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/importers/shape_key_clash.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/surface_grab.hpp>
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/cr_ownership.hpp>
#include <echo/codecs/matbvh_resource.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/platform_types.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/zone_frames.hpp>
#include <ui/map_copy.hpp>
#include <ui/map_files.hpp>
#include <ui/map_templates.hpp>
#include <ui/material_library.hpp>
#include <ui/project_sidecars.hpp>
#include <ui/rulers.hpp>
#include <ui/scene_groups.hpp>
#include <ui/share_files.hpp>
#include <echo/persistence/versions.hpp>
#include <ui/mesh_source.hpp>
#include <ui/object_names.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/journal_lights.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/persistence/project.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/codecs/resource_refs.hpp>

namespace echo::ui {

namespace {

// A mode spec's family is the lower-case preset key ("arena"); the preset table maps it to its gametype.
std::string_view family_gametype(std::string_view family) {
    const std::optional<model::gameplay::Mode> mode = model::gameplay::mode_from_key(family);
    return model::gameplay::preset_of(mode.value_or(model::gameplay::Mode::Social)).gametype;
}

// Editor labels live beside the project, not in it: the project format is the document and its
// journal, and a display name is neither.
std::filesystem::path labels_path(const std::filesystem::path& project) {
    std::filesystem::path path = project;
    path += ".labels";
    return path;
}

// One `0x<nodeid hex>\t<label>` per line. A line that does not parse is skipped: a lost display
// name costs the user a generated label, never a wrong one.
EditorLabels read_labels(const std::filesystem::path& project) {
    EditorLabels labels;
    std::ifstream in(labels_path(project), std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos || tab + 1 == line.size()) continue;
        char* end = nullptr;
        const unsigned long long nodeid = std::strtoull(line.c_str(), &end, 16);
        if (end != line.c_str() + tab || nodeid == 0) continue;
        labels[nodeid] = line.substr(tab + 1);
    }
    return labels;
}

constinit AgentKeysSidecar g_agent_keys{};

std::filesystem::path agent_keys_path(const std::filesystem::path& project) {
    std::filesystem::path path = project;
    path += ".agentkeys.json";
    return path;
}

bool write_agent_keys_text(const std::filesystem::path& project, const std::string& text) {
    const std::filesystem::path path = agent_keys_path(project);
    std::error_code             ec;
    if (text.empty()) {
        std::filesystem::remove(path, ec);
        return !ec;
    }
    std::filesystem::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out.flush()) return false;
    }
    std::filesystem::rename(temp, path, ec);
    return !ec;
}

bool write_agent_keys(const EditorController& controller, const std::filesystem::path& project) {
    return g_agent_keys.text == nullptr || write_agent_keys_text(project, g_agent_keys.text(controller));
}

std::string read_agent_keys_text(const std::filesystem::path& project) {
    std::ifstream in(agent_keys_path(project), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void restore_agent_keys(EditorController& controller, const std::string& text) {
    if (g_agent_keys.restore != nullptr && !text.empty()) g_agent_keys.restore(controller, text);
}

bool write_labels(const std::filesystem::path& project, const EditorLabels& labels) {
    const std::filesystem::path path = labels_path(project);
    std::error_code ignored;
    if (labels.empty()) {
        std::filesystem::remove(path, ignored);
        return true;
    }
    std::vector<std::pair<u64, const std::string*>> sorted;
    sorted.reserve(labels.size());
    for (const auto& [nodeid, label] : labels) sorted.push_back({nodeid, &label});
    std::sort(sorted.begin(), sorted.end());
    // Written aside and renamed over, so a failed write leaves the previous file intact.
    std::filesystem::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        for (const auto& [nodeid, label] : sorted) {
            char id[24];
            std::snprintf(id, sizeof id, "0x%016llX", static_cast<unsigned long long>(nodeid));
            out << id << '\t' << *label << '\n';
        }
        out.close();
        if (!out) {
            std::filesystem::remove(temp, ignored);
            return false;
        }
    }
    std::error_code error;
    std::filesystem::rename(temp, path, error);
    if (error) std::filesystem::remove(temp, ignored);
    return !error;
}

// Tabs and line breaks would split the labels file; a label is one line of plain text.
std::string clean_label(std::string_view typed) {
    std::string label;
    for (char c : typed) label += (c == '\t' || c == '\r' || c == '\n') ? ' ' : c;
    const std::size_t first = label.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    label.erase(0, first);
    label.erase(label.find_last_not_of(' ') + 1);
    constexpr std::size_t kMaxLabel = 128;
    if (label.size() > kMaxLabel) label.resize(kMaxLabel);
    return label;
}

template <class R>
std::vector<Diagnostic> diagnostics_of(const R& r) {
    return {r.diagnostics().begin(), r.diagnostics().end()};
}

// A TransformChanged may be a reparent; the hierarchy is rebuilt only when it no longer agrees.
bool same_transform(const Transform& a, const Transform& b) noexcept {
    return std::memcmp(&a, &b, sizeof(Transform)) == 0;
}

template <class T>
bool same_bits(const T& a, const T& b) noexcept {
    return std::memcmp(&a, &b, sizeof(T)) == 0;
}

// The actor's index in the document, found through the hierarchy's id map instead of a scan.
u32 live_index(const HierarchyModel& tree, const std::vector<model::Actor>& actors, ActorId id) noexcept {
    const u32 index = tree.index_of(id);
    return index < actors.size() && actors[index].id == id ? index : HierarchyModel::kInvalid;
}

Vec3 add(Vec3 a, Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 mul(Vec3 a, Vec3 b) noexcept { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
Vec3 scaled(Vec3 v, f32 k) noexcept { return {v.x * k, v.y * k, v.z * k}; }
Vec3 cross(Vec3 a, Vec3 b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

// A zero scale axis has no inverse: the ratio through it is taken as 1 and the offset along it as 0.
f32 ratio(f32 num, f32 den) noexcept { return den == 0.f ? 1.f : num / den; }
f32 reciprocal(f32 v) noexcept { return v == 0.f ? 0.f : 1.f / v; }

Quat normalized(Quat q) noexcept {
    const f32 length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (length == 0.f) return {};
    return {q.x / length, q.y / length, q.z / length, q.w / length};
}
Quat conjugate(Quat q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
Quat mul(Quat a, Quat b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Vec3 rotate(Quat q, Vec3 v) noexcept {
    const Vec3 axis{q.x, q.y, q.z};
    const Vec3 t = scaled(cross(axis, v), 2.f);
    return add(add(v, scaled(t, q.w)), cross(axis, t));
}

struct Followed {
    Transform transform;
    bool      approximate{false};
};

// A descendant under its dragged ancestor's delta D = now * inverse(start). The position is exactly
// D applied; the rotation turns by the ancestor's rotation delta; the scale multiplies per axis,
// which is exact only when the scale change is uniform or the child is aligned with the ancestor.
Followed follow(const Transform& start, const Transform& now, const Transform& child) noexcept {
    const Quat from = normalized(start.rot);
    const Quat to = normalized(now.rot);
    const Quat child_rot = normalized(child.rot);
    const Vec3 scale_ratio{ratio(now.scale.x, start.scale.x), ratio(now.scale.y, start.scale.y),
                           ratio(now.scale.z, start.scale.z)};
    const Vec3 unscale{reciprocal(start.scale.x), reciprocal(start.scale.y), reciprocal(start.scale.z)};
    const Vec3 offset = mul(rotate(conjugate(from), sub(child.pos, start.pos)), unscale);

    Followed out;
    out.transform.pos = add(now.pos, rotate(to, mul(offset, now.scale)));
    out.transform.rot = normalized(mul(mul(to, conjugate(from)), child_rot));
    out.transform.scale = mul(child.scale, scale_ratio);

    constexpr f32 kTolerance = 1e-5f;
    const f32 largest = std::max({std::abs(scale_ratio.x), std::abs(scale_ratio.y), std::abs(scale_ratio.z)});
    const bool uniform = std::abs(scale_ratio.x - scale_ratio.y) <= kTolerance * largest &&
                         std::abs(scale_ratio.x - scale_ratio.z) <= kTolerance * largest;
    const Quat relative = mul(conjugate(from), child_rot);
    out.approximate = !uniform && std::abs(relative.w) < 1.f - kTolerance;
    return out;
}

}  // namespace

Transform follow_transform(const Transform& start, const Transform& now, const Transform& other) noexcept {
    return follow(start, now, other).transform;
}

bool Selection::contains(ActorId id) const noexcept {
    return members_.contains(static_cast<u32>(id));
}

std::optional<ActorId> Selection::primary() const noexcept {
    if (order_.empty()) return std::nullopt;
    return order_.back();
}

void Selection::apply(std::span<const ActorId> ids, SelectMode mode) {
    scene_object_.reset();
    if (mode == SelectMode::Replace) clear();
    for (ActorId id : ids) {
        const bool present = contains(id);
        const bool want = mode == SelectMode::Toggle ? !present : mode != SelectMode::Remove;
        if (want && !present) {
            members_.insert(static_cast<u32>(id));
            order_.push_back(id);
        } else if (!want && present) {
            erase(id);
        }
    }
}

bool Selection::erase(ActorId id) {
    if (members_.erase(static_cast<u32>(id)) == 0) return false;
    order_.erase(std::find(order_.begin(), order_.end(), id));
    return true;
}

void Selection::clear() {
    order_.clear();
    members_.clear();
    lights_.clear();
    scene_object_.reset();
    backdrop_.clear();
}

std::span<const BackdropPick> Selection::backdrop() const noexcept {
    if (!scene_object_ || scene_object_->type != SceneObjectRef::Type::BackdropDraw) return {};
    return backdrop_;
}

bool Selection::contains_light(LightId id) const noexcept {
    return std::find(lights_.begin(), lights_.end(), id) != lights_.end();
}

bool Selection::erase_light(LightId id) {
    const auto it = std::find(lights_.begin(), lights_.end(), id);
    if (it == lights_.end()) return false;
    lights_.erase(it);
    if (scene_object_ && scene_object_->type == SceneObjectRef::Type::Light) scene_object_.reset();
    return true;
}

std::vector<u32> owned_light_rows(const model::Document& doc, ActorId owner) {
    std::vector<u32> rows;
    for (std::size_t i = 0; i < doc.lights.size(); ++i) {
        if (doc.lights[i].attached_to == owner) rows.push_back(static_cast<u32>(i));
    }
    return rows;
}

namespace {

// §7 identity: the engine id first, then the row.
std::optional<u32> scene_light_row(const model::Document& doc, const SceneObjectRef& ref) {
    if (ref.key != 0) {
        for (std::size_t i = 0; i < doc.lights.size(); ++i) {
            if (model::light_engine_id(doc.lights[i]) == ref.key) return static_cast<u32>(i);
        }
    }
    if (ref.index < doc.lights.size()) return ref.index;
    return std::nullopt;
}

Status shape_group_refusal() {
    Status status;
    status.add({Severity::Blocking, "UI.SCENE_OBJECT.READ_ONLY",
                "This shape group belongs to the level's scene and cannot be edited here yet.", {}, {}});
    return status;
}

bool shape_group_selected(const Selection& selection) noexcept {
    const std::optional<SceneObjectRef> object = selection.scene_object();
    return object && object->type == SceneObjectRef::Type::ShapeGroup;
}

}  // namespace

namespace {

// The Duplicate asset copies an object's model reaches: the model row and the rows that name it, then every copy
// one of those rows names, and so on down the chain. Wider than the one object, never narrower.
std::vector<model::DerivedMark> marks_reaching(const model::Document& doc, u64 model_name) {
    std::vector<model::DerivedMark> out;
    if (model_name == 0 || doc.derived_marks.empty()) return out;
    std::unordered_set<u32> reached;
    for (const model::Resource& r : doc.resources) {
        if (static_cast<u64>(r.name) != model_name) continue;
        reached.insert(static_cast<u32>(r.id));
        for (const codecs::RefSite& site : codecs::find_refs(doc, r.id, model_name).sites) reached.insert(static_cast<u32>(site.referrer));
    }
    std::vector<bool> taken(doc.derived_marks.size());
    for (bool grew = true; grew;) {
        grew = false;
        for (std::size_t i = 0; i < doc.derived_marks.size(); ++i) {
            if (taken[i]) continue;
            const model::DerivedMark& mark = doc.derived_marks[i];
            const auto copy = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return r.kind == mark.kind && r.name == mark.name; });
            if (copy == doc.resources.end()) continue;
            const bool named = reached.contains(static_cast<u32>(copy->id))
                               || std::ranges::any_of(codecs::find_refs(doc, copy->id, static_cast<u64>(mark.name)).sites,
                                                      [&](const codecs::RefSite& site) { return reached.contains(static_cast<u32>(site.referrer)); });
            if (!named) continue;
            taken[i] = true;
            out.push_back(mark);
            reached.insert(static_cast<u32>(copy->id));
            grew = true;
        }
    }
    return out;
}

// The objects a project's Hierarchy cannot hold where they are: one per parent cycle (its lowest id, the one
// VAL.PARENT.CYCLE reports) and every object attached to one that no longer exists (VAL.PARENT.MISSING).
std::vector<ActorId> unholdable_parent_links(const model::Document& doc, std::vector<std::string>& cycles, std::vector<std::string>& orphans) {
    std::unordered_map<u32, const model::Actor*> by_id;
    for (const model::Actor& a : doc.actors) by_id.emplace(static_cast<u32>(a.id), &a);
    const auto label = [](const model::Actor& a) { return shown_object_name(a); };
    enum : u8 { Unseen, OnPath, Done };
    std::unordered_map<u32, u8> state;
    std::vector<ActorId>        out;
    for (const model::Actor& start : doc.actors) {
        std::vector<u32> path;
        for (const model::Actor* at = &start; at != nullptr;) {
            const u32 id = static_cast<u32>(at->id);
            const u8  seen = state[id];
            if (seen == Done) break;
            if (seen == OnPath) {
                const auto from = std::ranges::find(path, id);
                const u32  lowest = *std::min_element(from, path.end());
                out.push_back(static_cast<ActorId>(lowest));
                cycles.push_back(label(*by_id.at(lowest)));
                break;
            }
            state[id] = OnPath;
            path.push_back(id);
            if (!at->parent) break;
            const auto parent = by_id.find(static_cast<u32>(*at->parent));
            if (parent == by_id.end()) {
                out.push_back(at->id);
                orphans.push_back(label(*at));
                break;
            }
            at = parent->second;
        }
        for (const u32 id : path) state[id] = Done;
    }
    return out;
}

std::string name_list(const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) {
        out += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + ("\"" + names[i] + "\"");
    }
    return out;
}

}  // namespace

void install_agent_keys_sidecar(AgentKeysSidecar hooks) { g_agent_keys = hooks; }

EditorController::EditorController() : quest_library_(std::make_shared<QuestLibrary>()) {
    detail::session_edited_by(session_, *this);
}

namespace {

// What a light's shown name reads (light_shown_name): its name, or, with none, its kind.
std::string light_name_source(const model::SceneLight& light) {
    if (!light.name.empty()) return "n" + light.name;
    return "k" + std::to_string(static_cast<int>(model::read_fields(light).kind));
}

}  // namespace

void EditorController::seed_light_names() {
    light_names_seen_.clear();
    if (!session_.is_open()) return;
    for (const model::SceneLight& light : document().lights) light_names_seen_.emplace(light.id, light_name_source(light));
}

bool EditorController::light_name_changed(LightId id) {
    const model::SceneLight* light = session_.commands().editor().light(id);
    if (light == nullptr) return light_names_seen_.erase(id) != 0;
    std::string source = light_name_source(*light);
    const auto [seen, added] = light_names_seen_.try_emplace(id, source);
    if (added) return true;
    if (seen->second == source) return false;
    seen->second = std::move(source);
    return true;
}

Status EditorController::after_document_replaced(Status status) {
    ++generation_;
    if (session_.project_path() != on_disk_.project) on_disk_ = {};
    seed_light_names();
    note_document_edited();
    for (const Diagnostic& d : follow_project_numbers(session_.project_path()).diagnostics()) status.add(d);
    number_unnamed(session_.names(), document());
    preview_start_.clear();
    preview_now_.clear();
    label_undo_.clear();
    label_redo_.clear();
    rule_undo_.clear();
    rule_redo_.clear();
    if (status.ok()) saved_labels_ = labels_;
    visibility_.clear();
    const bool had_selection = !selection_.empty();
    selection_.clear();
    issues_.clear();
    if (session_.is_open()) {
        for (const Diagnostic& d : session_.diagnostics()) {
            if (d.severity != Severity::Info) issues_.push_back({d.severity, d.code, d.message, {}});
        }
    }
    publish_reset();
    custom_wavs_to_delete_.clear();
    install_custom_sound_events(custom_sound_events(session_.custom_sounds()));
    if (had_selection) notify_selection();
    return status;
}

Status EditorController::open_stock_level(const std::filesystem::path& corpus_root,
                                          std::string_view stem, std::span<const u64> omit) {
    if (edit_locked()) return refuse_locked();
    Status status = session_.open_stock_level(corpus_root, stem, omit);
    if (status.ok()) {
        labels_.clear();
        import_sources_.clear();
        texture_sources_.clear();
        mated::reset_sidecar(*this);
    }
    return after_document_replaced(std::move(status));
}

Status EditorController::open_quest_level(const quest::QuestSource& source, std::string_view quest_level,
                                          const std::filesystem::path& pc_corpus, const std::filesystem::path& cache_dir) {
    if (edit_locked()) return refuse_locked();
    const std::vector<u64> game_levels = session_.quest_game_levels();
    return open_staged_quest_level(pc_corpus, stage_quest_level_for_open(source, quest_level, pc_corpus, cache_dir, game_levels, session_.quest_retarget(), nullptr));
}

Status EditorController::open_staged_quest_level(const std::filesystem::path& pc_corpus, const Result<StagedQuestLevel>& staged) {
    if (edit_locked()) return refuse_locked();
    Status status = session_.open_staged_quest_level(pc_corpus, staged);
    if (status.ok()) {
        labels_.clear();
        import_sources_.clear();
        texture_sources_.clear();
        mated::reset_sidecar(*this);
    }
    return after_document_replaced(std::move(status));
}

// Readers throw on some damage (a length no memory holds); a file from outside must not end the editor.
Status EditorController::open_or_refuse(const std::function<Status()>& open) {
    const u64 open_map = session_.generation();
    try {
        return open();
    } catch (const std::exception&) {
        if (session_.generation() != open_map) close();   // the new map is only half there
        return refuse("UI.OPEN.DAMAGED", "This map can't be opened: its file is damaged, or it needs more memory than this PC has free. "
                                         "Open its autosave if one is offered, or a backup copy of the map.");
    }
}

Status EditorController::open_project(const std::filesystem::path& path) {
    return open_or_refuse([&] { return open_project_file(path); });
}

Status EditorController::open_project_file(const std::filesystem::path& path) {
    if (edit_locked()) return refuse_locked();
    const std::shared_ptr<const MapMark> mark = mark_map_open(path);
    if (!mark) return refuse("UI.OPEN.ELSEWHERE", "This map is open in another EchoConstruct window. Go on there, or close it there first. "
                                                "If EchoConstruct has just crashed, wait a few seconds, then open the map again.");
    if (Status finished = finish_started_save(path); !finished.ok()) return finished;
    std::optional<HeldMap> held(std::in_place, path);
    if (!held->unreadable().empty()) return refuse("UI.OPEN.HELD", unreadable_text(held->unreadable()));
    const std::optional<MapStamp> stamp = map_stamp(path);
    std::string agent_keys;
    const u64   open_map = session_.generation();
    Status      status = session_.open_project(path);
    if (session_.generation() == open_map) return status;   // refused: the open map stays
    if (status.ok()) {
        on_disk_ = {path, mark, stamp};
        labels_ = read_labels(path);
        import_sources_ = read_import_sources(path);
        material_ledger_ = read_material_ledger(path);
        texture_sources_ = read_texture_sources(path);
        mated::read_sidecar(*this, path);
        agent_keys = read_agent_keys_text(path);
        if (std::optional<Diagnostic> carry = mated::resume_store_carry(path)) status.add(std::move(*carry));
        capture_import_placements();
    }
    held.reset();
    status = after_document_replaced(std::move(status));
    repair_opened_map(status, agent_keys);
    return status;
}

void EditorController::repair_opened_map(Status& status, const std::string& agent_keys) {
    if (status.ok()) {
        if (Status healed = heal_silent_sounds(); healed.ok()) {
            for (const Diagnostic& d : healed.diagnostics()) status.add(d);
        }
    }
    if (status.ok()) restore_agent_keys(*this, agent_keys);
    if (status.ok()) detail::forget_rules_source_for_test(*this);
    if (status.ok()) heal_parent_links(status);
    if (status.ok()) heal_placed_objects(status);
    if (status.ok()) heal_moving_imports(status);
    if (status.ok()) heal_objective_rules(status);
    if (status.ok() && !perf::mutant("legacy_map_keys_kept")) {
        const Status adopted = gamemode::adopt_play_panel_map_keys(*this);
        for (const Diagnostic& d : adopted.diagnostics()) status.add({Severity::Warning, d.code, d.message, {}, {}});
    }
    if (status.ok()) {
        for (const Diagnostic& d : screen_edits::drop_borrowed_scripts(*this).diagnostics()) {
            status.add(d);
            issues_.push_back({d.severity, d.code, d.message, {}});
        }
    }
    if (status.ok()) gamemode::restamp_unedited_mode(*this);
}

void EditorController::heal_objective_rules(Status& status) {
    const Status healed = take_objective_rules(*this, "Repair the match values", {});
    for (Diagnostic d : healed.diagnostics()) {
        if (healed.ok()) d.message += " Undo puts the old values back.";
        else d.severity = Severity::Warning;
        issues_.push_back({d.severity, d.code, d.message, {}});
        status.add(std::move(d));
    }
}

// A cycle or a missing parent (a hand-edited or older project) would leave the object out of the Hierarchy and
// block Play; moving it to the top keeps its world place (A13) and loses nothing.
void EditorController::heal_parent_links(Status& status) {
    if (perf::mutant("parent_cycle_refuse") || !ops_.reparent) return;
    std::vector<std::string>   cycles, orphans;
    const std::vector<ActorId> moved = unholdable_parent_links(document(), cycles, orphans);
    if (moved.empty()) return;
    const Status healed = apply_authored(ops_.reparent(document(), moved, ActorId{}), "stand on their own");
    if (!healed.ok()) {
        for (const Diagnostic& d : healed.diagnostics()) status.add(d);
        return;
    }
    std::string why;
    if (!cycles.empty()) why = name_list(cycles) + (cycles.size() == 1 ? " was" : " were") + " attached to itself through its own children";
    if (!orphans.empty()) {
        why += (why.empty() ? "" : ", and ") + name_list(orphans) + (orphans.size() == 1 ? " was" : " were")
               + " attached to an object that is no longer in the map";
    }
    const std::string notice = "Opened with objects that hang on each other in a circle: " + why + ". Moved " + (moved.size() == 1 ? "it" : "them")
                               + " to stand on its own; " + (moved.size() == 1 ? "its place" : "their places")
                               + " in the world did not change. Undo puts the old links back.";
    status.add(Diagnostic{Severity::Info, "UI.OPEN.PARENTS_HEALED", notice, {}, {}});
    issues_.push_back({Severity::Info, "UI.OPEN.PARENTS_HEALED", notice, {}});
}

Status EditorController::new_project(std::string_view level_name, std::string_view parent_name) {
    if (edit_locked()) return refuse_locked();
    Status status = session_.new_project(level_name, parent_name);
    if (status.ok()) {
        labels_.clear();
        import_sources_.clear();
        texture_sources_.clear();
        mated::reset_sidecar(*this);
    }
    return after_document_replaced(std::move(status));
}

void EditorController::start_history_here() {
    session_.start_history_here();
    after_document_replaced(Status{});
}

bool write_project_labels(const std::filesystem::path& project, const EditorLabels& labels) { return write_labels(project, labels); }
EditorLabels read_project_labels(const std::filesystem::path& project) { return read_labels(project); }
std::filesystem::path project_labels_path(const std::filesystem::path& project) { return labels_path(project); }
bool write_project_agent_keys(const std::filesystem::path& project, const std::string& text) { return write_agent_keys_text(project, text); }
std::filesystem::path project_agent_keys_path(const std::filesystem::path& project) { return agent_keys_path(project); }
std::optional<std::string> agent_keys_text(const EditorController& c) {
    return g_agent_keys.text == nullptr ? std::nullopt : std::optional<std::string>(g_agent_keys.text(c));
}

static void own_editor_parts(StagedSave& staged, const EditorSidecars& parts) {
    for (const char* part : {".imports", ".textures", ".labels", ".material_list"}) staged.owns(part);
    if (parts.materials != nullptr) {
        staged.owns(".materials");
        staged.owns(".file_pictures");
    }
    if (parts.agent_keys) staged.owns(".agentkeys.json");
}

Status EditorController::save_project(const std::filesystem::path& path) {
    const std::filesystem::path previous = session_.project_path();
    // A project already kept there (saved before this check existed) still saves in place: only a carry nests.
    if (const std::string refused = path == previous ? std::string() : mated::save_target_refusal(path); !refused.empty()) {
        Status inside;
        inside.add({Severity::Blocking, "UI.SAVE.INSIDE_STORE", refused, {}, {}});
        return inside;
    }
    const auto not_saved = [](const char* code, const std::string& why) {
        return Status(std::vector{Diagnostic{Severity::Blocking, code, "The map is not saved: " + why, {}, {}}});
    };
    std::error_code ec;
    const bool      in_place = !previous.empty() && (path == previous || std::filesystem::equivalent(path, previous, ec));
    if (const std::string why = map_path_refusal(path); !why.empty()) return not_saved("UI.SAVE.PATH", why);
    if (in_place && !std::filesystem::is_directory(path.parent_path(), ec))
        return not_saved("UI.SAVE.FOLDER_GONE", "its folder " + echo::path_utf8(path.parent_path()) + " is no longer there. If it was renamed or moved, use File, Save as and pick the new place.");
    const std::shared_ptr<const MapMark> mark = mark_map_open(path);
    if (!mark) return not_saved("UI.SAVE.ELSEWHERE", "that map is open in another EchoConstruct window. Close it there, or use File, Save as and pick another name.");
    if (save_cut_short(path)) {
        // This editor's own last save, stuck half way, or what a crash left of a save to `path`.
        if (Status finished = finish_started_save(path); !finished.ok()) return finished;
        if (in_place) on_disk_.stamp = map_stamp(path);
    }
    std::optional<Diagnostic> kept_other;
    if (const std::optional<MapStamp> now = map_stamp(path); in_place && now && on_disk_.stamp && *now != *on_disk_.stamp) {
        if (!keep_as_version(path, "Changed outside this window").ok())
            return not_saved("UI.SAVE.CHANGED", "another program changed its file since you opened it, and that state could not be kept. Use File, Save as and pick another name.");
        kept_other = Diagnostic{Severity::Warning, "UI.SAVE.CHANGED",
                                "Another program changed this map's file since you opened it. That state is kept under File, Versions as \"Changed outside this window\".", {}, {}};
    }
    const Status room = make_room_for_autosave(path);
    if (!room.ok()) return room;
    bool moved_scripts = false;
    if (const script::GraphStore* store = session_.graphs().get()) {
        const std::size_t steps = session_.history_group_count();
        Status moved = gamemode::follow_map_rename(*this, *store, session_.export_map_name(), session_.export_map_name_at(path));
        if (!moved.ok()) return moved;
        moved_scripts = session_.history_group_count() != steps;
    }
    StagedSave               staged(path);
    EditorSession::StagedMap map;
    EditorSidecars           sidecars;
    Status                   status = session_.stage_save(staged, path, map);
    const auto               add = [&status](const Status& more) {
        for (const Diagnostic& d : more.diagnostics()) status.add(d);
    };
    if (status.ok()) {
        if (!previous.empty() && !in_place) add(carry_other_files(staged.base(), previous));
        sidecars = save_sidecars(document());
        sidecars.store_owner = path;
        add(parts_not_saved(write_project_sidecars(staged.base(), nullptr, &sidecars, nullptr)));
        own_editor_parts(staged, sidecars);
        if (!in_place) staged.replaces_whole_map();
    }
    if (status.ok()) add(staged.commit());
    if (!status.ok()) {
        if (moved_scripts) undo();
        return status;
    }
    session_.saved_as(path, std::move(map));
    on_disk_ = {path, mark, map_stamp(path)};
    material_ledger_ = std::move(sidecars.ledger);
    saved_labels_ = labels_;
    remove_autosave(path);
    remove_deleted_custom_wavs();
    if (kept_other) status.add(*std::move(kept_other));
    add(room);
    for (const Diagnostic& d : save_unnamed_numbers(path).diagnostics()) status.add(d);
    if (std::optional<Diagnostic> carry = mated::start_store_carry(previous, path)) status.add(std::move(*carry));
    return status;
}

Status EditorController::autosave(const std::filesystem::path& untitled) {
    std::optional<AutosaveJob> job = autosave_job(untitled);
    if (!job) return {};
    Status status = write_autosave_job(*job);
    autosave_job_written(*job, status);
    return status;
}

std::optional<EditorController::AutosaveJob> EditorController::autosave_job(const std::filesystem::path& untitled) const {
    // Renames live here, not in the session's history: a rename alone is still work to autosave.
    const bool labels_changed = labels_dirty();
    if (!session_.is_open() || (!session_.dirty() && !labels_changed)) return std::nullopt;
    std::optional<EditorSession::AutosaveSnapshot> snapshot = session_.autosave_snapshot(untitled, labels_changed);
    if (!snapshot) return std::nullopt;
    EditorSidecars parts = save_sidecars(document());
    parts.materials = nullptr;
    return AutosaveJob{std::move(*snapshot), std::make_shared<const EditorSidecars>(std::move(parts)), generation_};
}

Status EditorController::write_autosave_job(AutosaveJob& job) {
    const std::filesystem::path autosave = persist::autosave_path_for(job.session.beside);
    const Status                room = make_room_for_autosave(job.session.beside);
    if (!room.ok()) return room;
    StagedSave staged(autosave);
    Status     status = EditorSession::write_autosave_snapshot(job.session, staged.base());
    if (!status.ok()) return status;
    const auto add = [&status](const Status& more) {
        for (const Diagnostic& d : more.diagnostics()) status.add(d);
    };
    add(parts_not_saved(write_project_sidecars(staged.base(), job.session.parts.get(), job.parts.get(), nullptr)));
    if (!status.ok()) return status;
    own_editor_parts(staged, *job.parts);
    for (const char* part : {".mode", ".rules", ".files", ".sounds"}) staged.owns(part);
    add(staged.commit());
    note_own_autosave(autosave);
    add(room);
    return status;
}

void EditorController::autosave_job_written(const AutosaveJob& job, const Status& written) {
    if (job.generation != generation_) return;
    if (!written.ok()) return;
    session_.autosave_written(job.session);
    // These read live controller state, so they are written here on the UI thread, not in the job.
    const std::filesystem::path autosave = persist::autosave_path_for(job.session.beside);
    mated::write_sidecar(*this, autosave);
    if (!session_.project_path().empty()) return;   // a saved map's folders and rulers are beside it already
    write_scene_beside(*this, autosave);
    write_rulers_beside(*this, autosave);
}

Status EditorController::recover_autosave(const std::filesystem::path& autosave,
                                          const std::filesystem::path& project) {
    return open_or_refuse([&] { return recover_autosave_file(autosave, project); });
}

Status EditorController::recover_autosave_file(const std::filesystem::path& autosave, const std::filesystem::path& project) {
    std::shared_ptr<const MapMark> mark;
    if (!project.empty()) {
        mark = mark_map_open(project);
        if (!mark) return refuse("UI.OPEN.ELSEWHERE", "This map is open in another EchoConstruct window. Go on there, or close it there first. "
                                                    "If EchoConstruct has just crashed, wait a few seconds, then open the map again.");
        if (Status finished = finish_started_save(project); !finished.ok()) return finished;
    }
    if (Status finished = finish_started_save(autosave); !finished.ok()) return finished;
    // Older autosaves and versions hold no game mode; the saved map's is the one they ran.
    const std::filesystem::path own_mode = session_sidecar_path(autosave, ".mode"), saved_mode = session_sidecar_path(project, ".mode");
    std::error_code             ec;
    if (!project.empty() && !std::filesystem::exists(own_mode, ec) && std::filesystem::exists(saved_mode, ec)) {
        std::filesystem::copy_file(saved_mode, own_mode, ec);
        if (ec) return refuse("UI.OPEN.HELD", unreadable_text(saved_mode));
    }
    std::optional<HeldMap> held(std::in_place, autosave);
    if (!held->unreadable().empty()) return refuse("UI.OPEN.HELD", unreadable_text(held->unreadable()));
    std::string agent_keys;
    const u64   open_map = session_.generation();
    Status      status = session_.recover(autosave, project);
    if (session_.generation() == open_map) return status;   // refused: the open map stays
    if (status.ok()) {
        note_own_autosave(autosave);
        on_disk_ = {project, mark, project.empty() ? std::nullopt : map_stamp(project)};
        labels_ = read_labels(autosave);
        import_sources_ = read_import_sources(autosave);
        texture_sources_ = read_texture_sources(autosave);
        material_ledger_ = read_material_ledger(autosave);
        if (material_ledger_.empty() && !project.empty()) material_ledger_ = read_material_ledger(project);   // an older autosave has none
        mated::read_sidecar(*this, autosave);
        agent_keys = read_agent_keys_text(autosave);
        if (std::optional<Diagnostic> carry = mated::resume_store_carry(project)) status.add(std::move(*carry));
        capture_import_placements();
    }
    held.reset();
    status = after_document_replaced(std::move(status));
    repair_opened_map(status, agent_keys);
    if (status.ok() && project.empty()) {
        read_scene_beside(*this, autosave);
        read_rulers_beside(*this, autosave);
    }
    saved_labels_.clear();   // the renames are recovered work too, not what the project file holds
    return status;
}

void EditorController::close() {
    session_.close();
    labels_.clear();
    import_sources_.clear();
    texture_sources_.clear();
    mated::reset_sidecar(*this);
    MapCopy::forget_all();
    after_document_replaced({});
}

void EditorController::select(std::span<const ActorId> ids, SelectMode mode) {
    end_light_edit();
    end_material_edit();
    std::vector<ActorId> live;
    if (session_.is_open()) {
        const model::DocumentEditor& editor = session_.commands().editor();
        for (ActorId id : ids) {
            if (editor.actor(id) != nullptr) live.push_back(id);
        }
    }
    selection_.apply(live, mode);
    notify_selection();
}

void EditorController::select_box(std::span<const ActorId> actors, std::span<const LightId> lights, SelectMode mode) {
    end_light_edit();
    end_material_edit();
    if (!session_.is_open()) return;
    const model::DocumentEditor& editor = session_.commands().editor();
    std::vector<ActorId> live;
    for (ActorId id : actors) {
        if (editor.actor(id) != nullptr) live.push_back(id);
    }
    selection_.apply(live, mode);
    for (LightId id : lights) {
        if (editor.light(id) == nullptr) continue;
        if (mode == SelectMode::Remove) selection_.erase_light(id);
        else if (!selection_.contains_light(id)) selection_.lights_.push_back(id);
    }
    notify_selection();
}

void EditorController::select_scene_object(std::optional<SceneObjectRef> ref) {
    end_light_edit();
    end_material_edit();
    selection_.clear();
    if (ref && session_.is_open()) {
        if (ref->type == SceneObjectRef::Type::ShapeGroup || ref->type == SceneObjectRef::Type::CollisionBody
            || ref->type == SceneObjectRef::Type::StaticStrip || ref->type == SceneObjectRef::Type::BackdropDraw) {
            selection_.scene_object_ = ref;
        } else if (ref->type == SceneObjectRef::Type::VolumetricLight) {
            if (ref->index < volumetric_lights().size()) selection_.scene_object_ = ref;
        } else if (ref->type == SceneObjectRef::Type::ReflectionProbe) {
            const model::ProbeSetBody* body = bakes::document_probe_set(document());
            if (body != nullptr && ref->index < bakes::probe_set_from_body(*body).probes.size()) selection_.scene_object_ = ref;
        } else if (const std::optional<u32> row = scene_light_row(document(), *ref)) {
            const model::SceneLight& light = document().lights[*row];
            if (light.attached_to && session_.commands().editor().actor(*light.attached_to) != nullptr) {
                selection_.apply(std::span<const ActorId>(&*light.attached_to, 1), SelectMode::Replace);
            } else {
                selection_.lights_.push_back(light.id);
                selection_.scene_object_ = SceneObjectRef{SceneObjectRef::Type::Light, *row, model::light_engine_id(light)};
            }
        }
    }
    notify_selection();
}

std::optional<Aabb> EditorController::selected_light_bounds() const {
    if (!session_.is_open()) return std::nullopt;
    std::optional<Aabb> box;
    for (const model::SceneLight& light : document().lights) {
        if (!selection_.contains_light(light.id)) continue;
        const Result<Trs> world = model::light_world_pose(document(), light);
        if (!world.has_value()) continue;
        const model::LightFields fields = model::read_fields(light);
        const f32  radius = fields.kind != LightKind::Directional && fields.range > 0.f ? fields.range : 1.f;
        const Vec3 c = world.value().pos;
        const Aabb b{{c.x - radius, c.y - radius, c.z - radius}, {c.x + radius, c.y + radius, c.z + radius}};
        if (!box) {
            box = b;
            continue;
        }
        box->lo = {std::min(box->lo.x, b.lo.x), std::min(box->lo.y, b.lo.y), std::min(box->lo.z, b.lo.z)};
        box->hi = {std::max(box->hi.x, b.hi.x), std::max(box->hi.y, b.hi.y), std::max(box->hi.z, b.hi.z)};
    }
    return box;
}

void EditorController::clear_selection() {
    end_light_edit();
    end_material_edit();
    if (selection_.empty() && selection_.lights().empty() && !selection_.scene_object()) return;
    selection_.clear();
    notify_selection();
}

void EditorController::begin_transform_preview(std::span<const ActorId> ids) {
    cancel_transform_preview();
    if (!session_.is_open()) return;
    const std::vector<model::Actor>& actors = document().actors;
    const HierarchyModel& tree = session_.hierarchy();
    std::unordered_set<u32> chosen;
    for (ActorId id : ids) {
        if (live_index(tree, actors, id) != HierarchyModel::kInvalid) chosen.insert(static_cast<u32>(id));
    }
    const auto has_chosen_ancestor = [&](u32 index) {
        for (std::size_t depth = 0; depth < actors.size(); ++depth) {   // bounded against a parent cycle
            const std::optional<ActorId>& parent = actors[index].parent;
            if (!parent.has_value()) return false;
            if (chosen.contains(static_cast<u32>(*parent))) return true;
            index = live_index(tree, actors, *parent);
            if (index == HierarchyModel::kInvalid) return false;
        }
        return false;
    };

    std::vector<u32> pending;
    for (ActorId id : ids) {
        const u32 index = live_index(tree, actors, id);
        if (index == HierarchyModel::kInvalid || preview_start_.contains(static_cast<u32>(id)) ||
            has_chosen_ancestor(index)) {
            continue;
        }
        preview_roots_.push_back(id);
        preview_order_.push_back(id);
        preview_start_.emplace(static_cast<u32>(id), actors[index].transform);
        std::vector<ActorId>& followers = preview_followers_[static_cast<u32>(id)];
        pending.assign(1, index);
        while (!pending.empty()) {
            const u32 at = pending.back();
            pending.pop_back();
            for (u32 child : tree.children(at)) {
                if (child >= actors.size()) continue;
                const model::Actor& actor = actors[child];
                if (visibility_.locked.contains(static_cast<u32>(actor.id))) continue;
                if (!preview_start_.emplace(static_cast<u32>(actor.id), actor.transform).second) continue;
                followers.push_back(actor.id);
                preview_order_.push_back(actor.id);
                pending.push_back(child);
            }
        }
    }
}

void EditorController::show_preview(ActorId id, const Transform& transform) {
    preview_now_[static_cast<u32>(id)] = transform;
    for (const PreviewListener& listener : preview_listeners_) listener(id, transform);
}

void EditorController::preview_transform(ActorId root, const Transform& transform) {
    const auto followers = preview_followers_.find(static_cast<u32>(root));
    if (followers == preview_followers_.end()) return;
    const Transform root_start = preview_start_.at(static_cast<u32>(root));
    show_preview(root, transform);
    for (ActorId follower : followers->second) {
        const Followed moved = follow(root_start, transform, preview_start_.at(static_cast<u32>(follower)));
        if (moved.approximate) {
            preview_approximate_.insert(static_cast<u32>(follower));
        } else {
            preview_approximate_.erase(static_cast<u32>(follower));
        }
        show_preview(follower, moved.transform);
    }
}

void EditorController::clear_preview() {
    preview_start_.clear();
    preview_now_.clear();
    preview_followers_.clear();
    preview_roots_.clear();
    preview_order_.clear();
    preview_approximate_.clear();
}

void EditorController::cancel_transform_preview() {
    for (ActorId id : preview_order_) {
        if (!preview_now_.contains(static_cast<u32>(id))) continue;
        for (const PreviewListener& listener : preview_listeners_) {
            listener(id, preview_start_.at(static_cast<u32>(id)));
        }
    }
    clear_preview();
}

Status EditorController::commit_transform(std::span<const std::pair<LightId, Transform>> lights) {
    if (edit_locked()) {
        cancel_transform_preview();
        return refuse_locked();
    }
    if (!session_.is_open()) {
        clear_preview();
        return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    }
    const std::vector<model::Actor>& actors = document().actors;
    const HierarchyModel& tree = session_.hierarchy();
    const std::optional<ActorId> dragged =
        preview_roots_.empty() ? std::nullopt : std::optional<ActorId>(preview_roots_.front());
    const bool approximate = !preview_approximate_.empty();
    // A two-root rotation also moves the roots, so the label follows the most specific change.
    std::string label = "Move";
    for (ActorId root : preview_roots_) {
        const auto now = preview_now_.find(static_cast<u32>(root));
        if (now == preview_now_.end()) continue;
        const Transform& start = preview_start_.at(static_cast<u32>(root));
        if (!same_bits(start.scale, now->second.scale)) {
            label = "Scale";
            break;
        }
        if (!same_bits(start.rot, now->second.rot)) label = "Rotate";
    }

    std::vector<inspect::ActorMove> moves;
    std::vector<ActorNameHash>      nodeids;
    moves.reserve(preview_now_.size());
    nodeids.reserve(preview_now_.size());
    for (ActorId id : preview_order_) {
        const auto next = preview_now_.find(static_cast<u32>(id));
        if (next == preview_now_.end()) continue;
        const Transform& start = preview_start_.at(static_cast<u32>(id));
        const u32 index = live_index(tree, actors, id);
        const model::Actor* actor =
            index == HierarchyModel::kInvalid ? session_.commands().editor().actor(id) : &actors[index];
        if (actor == nullptr || same_transform(start, next->second)) continue;
        moves.push_back({id, start, next->second});
        nodeids.push_back(actor->nodeid);
    }
    clear_preview();
    std::vector<persist::AuthoredCommand> light_moves;
    for (const auto& [id, world] : lights) {
        const auto light = std::ranges::find(document().lights, id, &model::SceneLight::id);
        if (light == document().lights.end()) continue;
        if (moves.empty()) {
            const Result<Trs> before = model::light_world_pose(document(), *light);
            if (before.has_value() && !same_bits(before.value().rot, world.rot)) label = "Rotate";
        }
        Result<persist::AuthoredCommand> authored = author_light_pose(*light, world);
        if (!authored.has_value()) return apply_authored(std::move(authored), "light move");
        light_moves.push_back(std::move(authored.value()));
    }
    if (moves.empty() && light_moves.empty()) return {};
    if (approximate) {
        note_action({Severity::Warning, "UI.MOVE.APPROX_SCALE",
                           "Scaling unevenly moved rotated children only approximately: each child's "
                           "scale was multiplied per axis, which cannot reproduce a skew. Check the "
                           "children, or scale them one at a time.",
                           dragged});
    }

    return commit_moves(std::move(moves), nodeids, label, std::move(light_moves));
}

Status EditorController::commit_moves(std::vector<inspect::ActorMove> moves, std::span<const ActorNameHash> nodeids,
                                      const std::string& label, std::vector<persist::AuthoredCommand> light_moves) {
    Status status;
    std::vector<persist::AuthoredCommand> parts;
    std::vector<inspect::ActorMove>       authored_moves;
    parts.reserve(moves.size());
    authored_moves.reserve(moves.size());
    for (std::size_t i = 0; i < moves.size(); ++i) {
        Result<persist::AuthoredCommand> authored =
            persist::author_set_transform(moves[i].id, nodeids[i], moves[i].after, moves[i].before);
        if (!authored.ok()) {
            for (const Diagnostic& d : authored.diagnostics()) {
                note_action({d.severity, d.code, d.message, moves[i].id});
                status.add(d);
            }
            continue;
        }
        parts.push_back(std::move(authored.value()));
        authored_moves.push_back(moves[i]);
    }
    if (parts.empty() && light_moves.empty()) return status;
    std::vector<persist::AuthoredCommand> extra;
    inspect::add_transform_dependents(document(), authored_moves, extra);
    door_zones_follow(*this, authored_moves, extra);
    const bool has_extra = !extra.empty();
    for (persist::AuthoredCommand& command : extra) parts.push_back(std::move(command));

    Status applied;
    if (!light_moves.empty()) {
        for (persist::AuthoredCommand& command : light_moves) parts.push_back(std::move(command));
        applied = apply_authored(persist::author_light_compound(document(), std::move(parts), label), "move");
    } else if (parts.size() > 1 && (ops_.compound || has_extra)) {
        applied = apply_authored(ops_.compound ? ops_.compound(std::move(parts), label)
                                               : persist::author_compound(std::move(parts), label),
                                 "move");
    } else {
        for (persist::AuthoredCommand& authored : parts) {
            const Status one = apply_to_session(Result<persist::AuthoredCommand>(std::move(authored)));
            for (const Diagnostic& d : one.diagnostics()) applied.add(d);
        }
        if (!hold_publish_) publish_changes();
    }
    for (const Diagnostic& d : applied.diagnostics()) status.add(d);
    // One commit is one whole gesture: a second drag of the same object is its own undo step.
    session_.seal_history();
    return status;
}

Status EditorController::commit_component_fields(std::span<const FieldWrite> writes, std::string label) {
    cancel_component_preview();
    std::vector<persist::AuthoredCommand> parts;
    parts.reserve(writes.size());
    for (const FieldWrite& w : writes) {
        const model::Actor* actor = session_.commands().editor().actor(w.actor);
        if (actor == nullptr || w.component_index < 0
            || static_cast<std::size_t>(w.component_index) >= actor->components.size()) {
            return refuse("UI.EDIT.NO_ACTOR", "The edited component is no longer in the level.");
        }
        const model::ComponentInstance& comp = actor->components[static_cast<std::size_t>(w.component_index)];
        const model::FieldValue* previous = nullptr;
        for (const auto& field : comp.fields) {
            if (field.first == w.field) previous = &field.second;
        }
        if (previous == nullptr) return refuse("UI.EDIT.NO_FIELD", "The component does not carry this field.");
        Result<persist::AuthoredCommand> authored = persist::author_set_field(
            actor->id, actor->nodeid, comp.system, comp.instance_name, w.field, w.value, *previous, label);
        if (!authored.ok()) return apply_authored(std::move(authored), "field edit");
        parts.push_back(std::move(authored.value()));
    }
    if (parts.empty()) return {};
    if (parts.size() == 1) return apply_authored(Result<persist::AuthoredCommand>(std::move(parts.front())), "field edit");
    return apply_authored(persist::author_compound(std::move(parts), std::move(label)), "field edit");
}

Status EditorController::replace_component(ActorId actor_id, int component_index, model::ComponentInstance next,
                                           std::string label) {
    const model::Actor* actor = session_.commands().editor().actor(actor_id);
    if (actor == nullptr || component_index < 0 || static_cast<std::size_t>(component_index) >= actor->components.size()) {
        return refuse("UI.EDIT.NO_ACTOR", "The edited component is no longer in the level.");
    }
    const model::ComponentInstance& current = actor->components[static_cast<std::size_t>(component_index)];
    if (current.system != next.system || current.instance_name != next.instance_name) {
        return refuse("UI.EDIT.WRONG_COMPONENT", "The replacement is a different component; nothing was changed.");
    }
    return apply_authored(persist::author_replace_component(document(), actor_id, std::move(next), label), "component edit");
}

Status EditorController::swap_static_model(ActorId actor_id, Symbol64 instance, u64 next_model, std::string label) {
    Result<persist::AuthoredCommand> swap = persist::author_swap_static_model(document(), actor_id, instance, next_model, label);
    const auto refused_with = [&](std::string_view code) {
        return !swap.has_value() && std::ranges::any_of(swap.diagnostics(), [&](const Diagnostic& d) { return d.code == code; });
    };
    const bool no_asset_row = refused_with("UI.MODEL.NO_ASSET_ROW") && !perf::mutant("model_no_asset_row_refuse");
    const bool no_placed_row = refused_with("UI.MODEL.NO_PLACED_ROW") && !perf::mutant("model_no_placed_row_refuse");
    if (no_asset_row || no_placed_row) {
        if (std::optional<Status> healed = swap_with_stock_rows(actor_id, instance, next_model, label, swap.diagnostics())) {
            return std::move(*healed);
        }
    }
    return apply_authored(std::move(swap), "model swap");
}

// UI.MODEL.NO_ASSET_ROW and UI.MODEL.NO_PLACED_ROW, healed in the swap's own undo entry: a stock level's template of the
// model writes its asset and shaderset rows as keys into the game's files when the level lacks them (no bytes are
// copied) and gives the prop its own row of the model, lit as a placed copy is, so no other prop is added. The
// level is the one the Content index lists the model under. nullopt for an imported model or a host with no Content
// index: the refusal stands as it was.
std::optional<Status> EditorController::swap_with_stock_rows(ActorId actor_id, Symbol64 instance, u64 next_model,
                                                             const std::string& label, std::span<const Diagnostic> refusal) {
    const model::Actor* target = model::find_actor(document(), actor_id);
    if (target == nullptr || !ops_.stock_level_of || !ops_.stock_template) return std::nullopt;
    const bool imported = std::ranges::any_of(document().resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == next_model;
    });
    if (imported) return std::nullopt;
    const auto refused_with = [&](std::span<const Diagnostic> why) {
        Status refused;
        for (const Diagnostic& d : refusal) refused.add(d);
        for (const Diagnostic& d : why) refused.add(d);
        return refused;
    };
    // Stock props mostly ship unnamed, so the messages quote what the Hierarchy shows.
    const auto        renamed = labels_.find(static_cast<u64>(target->nodeid));
    const std::string shown = renamed != labels_.end() ? renamed->second : actor_label(*target, session_.names());
    const Result<std::optional<std::string>> stock_level = ops_.stock_level_of(next_model);
    if (!stock_level.has_value()) return refused_with(stock_level.diagnostics());
    if (!stock_level.value()) {
        const std::string key = display_symbol(session_.names(), next_model);
        return refuse("UI.MODEL.NO_STOCK_LEVEL",
                      std::string("No level of the game draws the model ") + key + ", so \"" + shown + "\" can't be changed to it: there is nothing to make its rows from. Nothing was changed. "
                            "Pick a model the Library lists.");
    }
    const std::string&             level = *stock_level.value();
    Result<persist::ActorTemplate> donor = ops_.stock_template(level, next_model);
    if (!donor.has_value()) return refused_with(donor.diagnostics());
    const std::string target_name = shown_object_name(*target);
    const bool had_asset_row = std::ranges::none_of(refusal, [](const Diagnostic& d) { return d.code == "UI.MODEL.NO_ASSET_ROW"; });
    Status status = apply_authored(
        persist::author_swap_static_model_with_rows(document(), actor_id, instance, next_model, donor.value(), label), "model swap");
    if (!status.ok()) return status;
    if (had_asset_row) {
        status.add(Diagnostic{Severity::Info, "UI.MODEL.OWN_ROW",
                              "No other prop in this level draws that model any more, so \"" + shown
                                  + "\" now has a row of its own for it, made from " + level + "'s and lit like the baked prop "
                                  "nearest it until you finish the lighting. Nothing was copied, and no other prop was added.",
                              target_name, {}});
        return status;
    }
    status.add(Diagnostic{Severity::Info, "UI.MODEL.ROWS_CARRIED",
                          "This level had no rows for that model, so \"" + shown + "\" now draws it from rows of its own, made from " + level + "'s. They point at the game's own "
                              "files: nothing was copied, and no other prop was added.",
                          target_name, {}});
    return status;
}

namespace {

bool moves_object(CsNameHash system) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    static const CsNameHash kMovable  = codecs::system_of_type("CInstanceModelCRWin10");
    return system == kPlatform || system == kMovable;
}

bool moves_as_static_import(const model::Document& doc, const model::Actor& actor) {
    return std::ranges::any_of(actor.components, moves_object, &model::ComponentInstance::system) && imported_static_model(doc, actor);
}

}  // namespace

Status EditorController::add_component(ActorId actor_id, CsNameHash system, model::ComponentInstance init,
                                       std::string label) {
    init.system = system;
    const model::Actor* actor = model::find_actor(document(), actor_id);
    if (actor == nullptr || !moves_object(system) || !imported_static_model(document(), *actor)) {
        return apply_authored(persist::author_add_component(document(), actor_id, std::move(init), label), "add component");
    }
    const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    Status status = apply_grouped(persist::author_add_component(document(), actor_id, std::move(init), label), key, label, "add component");
    if (status.ok()) status = finish_moving_import(actor_id, key, label);
    if (!status.ok() && session_.commands().undo_depth() != depth) undo();
    return status;
}

// A part that moves an object works only on one the game builds as movable, so a fixed import becomes one with it.
Status EditorController::finish_moving_import(ActorId actor_id, CommandId key, const std::string& label) {
    const model::Actor* actor = model::find_actor(document(), actor_id);
    if (actor == nullptr || !moves_as_static_import(document(), *actor)) return {};
    return write_movable_rows(actor_id, key, label);
}

Status EditorController::add_components(ActorId actor_id, std::span<const CsNameHash> systems, std::string label) {
    std::vector<ComponentAdd> adds;
    for (const CsNameHash system : systems) adds.push_back({actor_id, system});
    return add_components(adds, std::move(label));
}

Status EditorController::add_components(std::span<const ComponentAdd> adds, std::string label) {
    // Each add is authored against the Document the previous one left, so they share a key, not a compound.
    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    Status status;
    for (const auto& [actor_id, system] : adds) {
        model::ComponentInstance init;
        init.system = system;
        const Status one =
            apply_grouped(persist::author_add_component(document(), actor_id, std::move(init), label), key, label, "add component");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        if (!one.ok()) break;
    }
    for (const ComponentAdd& add : adds) {
        if (!status.ok()) break;
        const Status movable = finish_moving_import(add.actor, key, label);
        for (const Diagnostic& d : movable.diagnostics()) status.add(d);
    }
    if (!status.ok() && session_.commands().undo_depth() != depth) undo();
    if (status.ok()) add_missing_parts(adds, key, label);
    return status;
}

namespace {
EditorController::MissingParts g_missing_parts = nullptr;
}

void EditorController::set_missing_parts(MissingParts missing) { g_missing_parts = missing; }

// A part that can't be added is left to Check map: what the user asked for stands.
void EditorController::add_missing_parts(std::span<const ComponentAdd> adds, CommandId key, const std::string& label) {
    if (g_missing_parts == nullptr) return;
    std::vector<ActorId> actors;
    for (const ComponentAdd& add : adds)
        if (std::ranges::find(actors, add.actor) == actors.end()) actors.push_back(add.actor);
    constexpr int kRounds = 4;   // a part added can need one of its own
    for (const ActorId id : actors) {
        for (int round = 0; round < kRounds; ++round) {
            const model::Actor* actor = model::find_actor(document(), id);
            if (actor == nullptr) break;
            bool added = false;
            for (const CsNameHash system : g_missing_parts(*actor)) {
                model::ComponentInstance init;
                init.system = system;
                Result<persist::AuthoredCommand> command = persist::author_add_component(document(), id, std::move(init), label);
                if (command.has_value() && apply_grouped(std::move(command), key, label, "add component").ok()) added = true;
            }
            if (!added) break;
        }
    }
}

Status EditorController::finish_placed_prop(ActorId drawn, std::span<const ActorId> parts,
                                            std::span<const CsNameHash> systems, codecs::CollisionShape shape,
                                            std::string label) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    // Every placement opens its undo entry under the newest paste serial; still joinable means nothing came after it.
    // Inside a batch every edit joins the batch's own entry.
    const CommandId key{0x8000'0000'0000'0000ull | paste_serial_};
    if (!session_.agent_group_open() && (paste_serial_ == 0 || !session_.commands().joins_open_group(key))) {
        return refuse("UI.PROP.NOT_PLACED", "The prop's placement is no longer the last edit, so nothing was added to it.");
    }
    if (static_cast<u32>(shape) > static_cast<u32>(codecs::CollisionShape::Simplified)) {
        return refuse("UI.COLLISION.SHAPE", "That collision shape does not exist; nothing was changed.");
    }
    const CollisionFieldEdit edit{codecs::collision_shape_field(),
                                  model::FieldValue{registry::ValueKind::U32, static_cast<u32>(shape)}};
    Status status = author_collision(parts, {&edit, 1}, label, key);
    for (const CsNameHash system : systems) {
        if (!status.ok()) break;
        const model::Actor* actor = session_.commands().editor().actor(drawn);
        if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "The prop is no longer in the level.");
        if (std::ranges::any_of(actor->components, [&](const model::ComponentInstance& c) { return c.system == system; })) continue;
        model::ComponentInstance init;
        init.system = system;
        const Status one =
            apply_grouped(persist::author_add_component(document(), drawn, std::move(init), label), key, label, "add component");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
    }
    return status;
}

Status EditorController::join_last_placement(std::vector<persist::AuthoredCommand> parts, std::string label) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const CommandId key{0x8000'0000'0000'0000ull | paste_serial_};
    if (!session_.agent_group_open() && (paste_serial_ == 0 || !session_.commands().joins_open_group(key))) {
        return refuse("UI.PLACEMENT.NOT_LAST", "The placement is no longer the last edit, so nothing was added to it.");
    }
    if (parts.empty()) return {};
    if (parts.size() == 1) {
        return apply_grouped(Result<persist::AuthoredCommand>(std::move(parts.front())), key, label, "placement");
    }
    return apply_grouped(persist::author_compound(std::move(parts), label), key, label, "placement");
}

u64 EditorController::open_placement_serial() const {
    const CommandId key{0x8000'0000'0000'0000ull | paste_serial_};
    return paste_serial_ != 0 && session_.commands().joins_open_group(key) ? paste_serial_ : 0;
}

Status EditorController::swap_static_model_as_prop(ActorId actor_id, Symbol64 instance, u64 next_model,
                                                   std::span<const CsNameHash> systems, codecs::CollisionShape shape,
                                                   std::string label) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::size_t depth = session_.commands().undo_depth();
    const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
    Status status = apply_grouped(persist::author_swap_static_model(document(), actor_id, instance, next_model, label), key,
                                  label, "model swap");
    if (!status.ok()) return status;
    const ActorId parts[] = {actor_id};
    const Status  finished = finish_placed_prop(actor_id, parts, systems, shape, label);
    for (const Diagnostic& d : finished.diagnostics()) status.add(d);
    if (!finished.ok() && session_.commands().undo_depth() != depth) {
        undo();
        session_.commands().discard_redo();
    }
    return status;
}

namespace {

struct MovableRows {
    std::vector<model::ComponentInstance>        added;
    std::vector<std::pair<CsNameHash, Symbol64>> removed;
};

Status refusal(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

// make_movable's row changes for one imported Static model, or its refusal.
Status movable_rows(const model::Document& doc, const model::Actor& actor, MovableRows& out) {
    static const CsNameHash kStatic      = codecs::system_of_type("CStaticInstanceModelCRWin10");
    static const CsNameHash kLevelBox    = codecs::system_of_type("CLevelAABBCRWin10");
    static const CsNameHash kPhysics     = codecs::system_of_type("CPhysicsCRWin10");
    static const CsNameHash kNetId       = codecs::system_of_type("CR15NetIdCRWin10");
    const std::optional<u64> mesh = imported_static_model(doc, actor) ? importers::static_model_of(actor)
                                                                     : imported_movable_model(doc, actor);
    if (!mesh) {
        return refusal("UI.MOVABLE.NOT_IMPORTED", "Only an imported model can be made movable; this object is not one.");
    }
    Result<std::vector<model::ComponentInstance>> recipe = importers::mesh::movable_mesh_components(static_cast<ResourceNameHash>(*mesh));
    if (!recipe.has_value()) return Status(std::vector<Diagnostic>(recipe.diagnostics().begin(), recipe.diagnostics().end()));

    // The game's movable set is the recipe's rows (transform, instance model, frustum cull, occlusion cull, bounding
    // sphere), each under its system's own name: the culls look up their partners by name (cocclusioncullcs.cpp:101),
    // so a row kept under the import's shared name leaves its partner unfound and the level fails to load. A row of
    // the recipe's system and name stays as it is; any other row of that system is replaced. This also repairs an
    // object made movable before the rows were renamed.
    for (const model::ComponentInstance& row : actor.components) {
        if (row.system == kStatic || row.system == kLevelBox) out.removed.emplace_back(row.system, row.instance_name);
    }
    // The static row's collision choice moves onto the instance-model row, where the export builds the movable's own
    // body from it (movable_bodies).
    static const CsNameHash kMovable = codecs::system_of_type("CInstanceModelCRWin10");
    const auto static_row = std::ranges::find(actor.components, kStatic, &model::ComponentInstance::system);
    for (model::ComponentInstance& row : recipe.value()) {
        if (row.system == kMovable && static_row != actor.components.end()) {
            for (const auto& [field, value] : static_row->fields) {
                if (!codecs::is_collision_field(field)) continue;
                const auto at = std::lower_bound(row.fields.begin(), row.fields.end(), field,
                                                 [](const auto& held, FieldId id) { return held.first < id; });
                if (at != row.fields.end() && at->first == field) at->second = value;
                else row.fields.emplace(at, field, value);
            }
        }
        bool kept = false;
        for (const model::ComponentInstance& held : actor.components) {
            if (held.system != row.system) continue;
            // A model row added on its own names no model: replaced too, or the export looks for a model that isn't there.
            if (held.instance_name == row.instance_name && (row.system != kMovable || imported_movable_model(doc, actor) == mesh)) kept = true;
            else out.removed.emplace_back(held.system, held.instance_name);
        }
        if (!kept) out.added.push_back(std::move(row));
    }
    const auto holds = [&](CsNameHash system) { return std::ranges::find(actor.components, system, &model::ComponentInstance::system) != actor.components.end(); };
    const auto set = [](model::ComponentInstance& row, std::string_view type, std::string_view field, model::FieldValue v) {
        if (const std::optional<FieldId> id = model::physics::field_id(type, field)) row.fields.emplace_back(*id, std::move(v));
    };
    // Under the stock name, which the graphs' Enable Collision addresses; a body under another name is renamed.
    const Symbol64 owner_name = static_cast<Symbol64>(static_cast<u64>(actor.nodeid));
    const Symbol64 body_name =
        g_mutant_physics_owner_name ? owner_name : persist::shared_component_name(doc, kPhysics).value_or(owner_name);
    // A body already under that name stays; a second one is the user's to remove (VAL.MOVABLE.INCOMPLETE says so), as
    // renaming it too would leave two rows of one name.
    const bool body_named = std::ranges::any_of(actor.components, [&](const model::ComponentInstance& row) {
        return row.system == kPhysics && row.instance_name == body_name;
    });
    const auto held_body = std::ranges::find(actor.components, kPhysics, &model::ComponentInstance::system);
    if (held_body != actor.components.end() && !body_named) {
        out.removed.emplace_back(held_body->system, held_body->instance_name);
        model::ComponentInstance renamed = *held_body;
        renamed.instance_name = body_name;
        out.added.push_back(std::move(renamed));
    }
    if (!holds(kPhysics)) {
        model::ComponentInstance body;
        body.system = kPhysics;
        body.instance_name = body_name;
        set(body, "CPhysicsCRWin10", "lookup_flags", model::FieldValue{registry::ValueKind::U32, u32{0}});
        set(body, "CPhysicsCRWin10", "component_flags", model::FieldValue{registry::ValueKind::U32, model::physics::kUseInstanceModel});
        set(body, "CPhysicsCRWin10", "initmass", model::FieldValue{registry::ValueKind::F32, 1.0f});
        set(body, "CPhysicsCRWin10", "assetname", model::FieldValue{registry::ValueKind::Sym, static_cast<Symbol64>(model::physics::kBodyFromModel)});
        out.added.push_back(std::move(body));
    }
    if (!holds(kNetId)) {
        model::ComponentInstance net_id;
        net_id.system = kNetId;
        out.added.push_back(std::move(net_id));
    }
    if (out.removed.empty() && out.added.empty()) {
        return refusal("UI.MOVABLE.ALREADY", "The object already carries the full movable set; nothing was changed.");
    }
    return {};
}

// One CPlatformCR row of the pair, with the values every one of mpl_arena_a's 100 tube rows carries: linear path,
// cycle mode 2 with stop-at-end (the engine resets t to 0 and disables the row when it arrives), no end event, no
// output actor. begin/end are points in the owner's parent frame; movers are unparented, so world. `spin` is the
// row's rotationx/y/z in degrees per second, applied every frame the row runs (B9: dt * 0.017453 * spin; stock 0).
std::optional<model::ComponentInstance> platform_row(Symbol64 name, Vec3 begin, Vec3 end, f32 speed, Vec3 spin) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    constexpr std::string_view kType  = "CPlatformCRWin10";
    constexpr Symbol64         kNone  = static_cast<Symbol64>(~0ull);
    using VK = registry::ValueKind;
    const std::pair<std::string_view, model::FieldValue> values[] = {
        {"lookup_flags", {VK::U32, u32{0}}},
        {"component_flags", {VK::U32, u32{1}}},
        {"init.outputactor.nodeid", {VK::Sym, kNone}},
        {"init.outputactor.type", {VK::U32, u32{0}}},
        {"init.outputactor.component", {VK::Sym, kNone}},
        {"init.initialdirection", {VK::U32, u32{0}}},
        {"init.initialpercent", {VK::F32, 0.0f}},
        {"init.init_flags", {VK::U32, u32{0}}},
        {"init.speed", {VK::F32, speed}},
        {"update.update_field0", {VK::F32, 0.0f}},
        {"update.rotationx", {VK::F32, spin.x}},
        {"update.rotationy", {VK::F32, spin.y}},
        {"update.rotationz", {VK::F32, spin.z}},
        {"update.maxrotation", {VK::Vec3, Vec3{}}},
        {"update.disableonend", {VK::U32, u32{1}}},
        {"update.onendevent", {VK::Sym, kNone}},
        {"update.pathtype", {VK::U32, u32{0}}},
        {"update.cyclemode", {VK::U32, u32{2}}},
        {"update.beginpoint", {VK::Vec3, begin}},
        {"update.endpoint", {VK::Vec3, end}},
        {"update.delaystart", {VK::F32, 0.0f}},
        {"update.useoutput", {VK::U32, u32{0}}},
    };
    model::ComponentInstance row;
    row.system        = kPlatform;
    row.instance_name = name;
    for (const auto& [field, value] : values) {
        const std::optional<FieldId> id = model::physics::field_id(kType, field);
        if (!id) return std::nullopt;
        row.fields.emplace_back(*id, value);
    }
    std::ranges::sort(row.fields, {}, &std::pair<FieldId, model::FieldValue>::first);
    return row;
}

// `values` written over `held`. A replace swaps the whole row, so a bare platform_row would drop what the add filled
// in (the table slot, the bitmap bit, the layout defaults) and the table could not be authored.
model::ComponentInstance written_over(model::ComponentInstance held, const model::ComponentInstance& values) {
    using Field = std::pair<FieldId, model::FieldValue>;
    for (const auto& [field, value] : values.fields) {
        const auto at = std::ranges::find(held.fields, field, &Field::first);
        if (at != held.fields.end()) {
            at->second = value;
        } else {
            held.fields.emplace_back(field, value);
        }
    }
    std::ranges::sort(held.fields, {}, &Field::first);
    return held;
}

// All of the rows in one step. A row added without a name takes the one its system's rows share in this level.
Result<persist::AuthoredCommand> change_rows(const model::Document& doc, ActorId id, MovableRows rows, const std::string& label) {
    const model::Actor* actor = model::find_actor(doc, id);
    for (model::ComponentInstance& row : rows.added) {
        if (row.instance_name != Symbol64{} || actor == nullptr) continue;
        row.instance_name = persist::shared_component_name(doc, row.system).value_or(static_cast<Symbol64>(static_cast<u64>(actor->nodeid)));
    }
    return persist::author_change_components(doc, id, rows.removed, std::move(rows.added), label);
}

// make_mover's check of one object. `movable` receives the rows that make a Static import movable first.
Status mover_check(const model::Document& doc, const model::Actor& actor, std::optional<MovableRows>& movable) {
    static const CsNameHash kStatic = codecs::system_of_type("CStaticInstanceModelCRWin10");
    if (actor.parent && perf::mutant("mover_parented_refuse")) {
        return refusal("UI.MOVER.PARENTED", "\"" + shown_object_name(actor) + "\" has a parent: a platform's points are in its parent's frame, "
                                            "so the animated mover takes only unparented objects (as every stock platform is).");
    }
    if (std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return c.system == kStatic; })) {
        MovableRows rows;
        if (Status refused = movable_rows(doc, actor, rows); !refused.ok()) {
            return refusal("UI.MOVER.STATIC", "\"" + shown_object_name(actor) + "\" is part of the level's walls and floors and can't be made movable: " +
                                                  refused.diagnostics().front().message);
        }
        movable = std::move(rows);
    }
    return {};
}

// A platform's points are in its parent's frame, and every stock platform is unparented, so a mover first moves its
// object to the top of the Hierarchy. author_reparent keeps the world place. Returns the Info that announces it.
std::optional<Diagnostic> unparent_for_mover(const model::Document& doc, ActorId id) {
    const model::Actor* actor = model::find_actor(doc, id);
    if (actor == nullptr || !actor->parent) return std::nullopt;
    const model::Actor* parent = model::find_actor(doc, *actor->parent);
    const std::string from = parent != nullptr ? " out of \"" + shown_object_name(*parent) + "\"" : "";
    return Diagnostic{Severity::Info, "UI.MOVER.PARENTED",
                      "Moved \"" + shown_object_name(*actor) + "\"" + from + " off the object it moved with, so it can move on its own; "
                      "its place in the world did not change. Undo puts it back.", actor->name, {}};
}

}  // namespace

Status EditorController::movable_refusal(ActorId actor_id) const {
    if (!session_.is_open()) return refusal("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Actor* actor = model::find_actor(document(), actor_id);
    if (actor == nullptr) return refusal("UI.EDIT.NO_ACTOR", "The object is no longer in the level.");
    MovableRows rows;
    return movable_rows(document(), *actor, rows);
}

Status EditorController::mover_refusal(ActorId actor_id) const {
    if (!session_.is_open()) return refusal("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Actor* actor = model::find_actor(document(), actor_id);
    if (actor == nullptr) return refusal("UI.EDIT.NO_ACTOR", "An object to move is no longer in the level.");
    std::optional<MovableRows> movable;
    return mover_check(document(), *actor, movable);
}

Status EditorController::make_movable(ActorId actor_id, std::string label) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Actor* actor = session_.commands().editor().actor(actor_id);
    if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "The object is no longer in the level.");
    MovableRows rows;
    if (Status refused = movable_rows(document(), *actor, rows); !refused.ok()) {
        for (const Diagnostic& d : refused.diagnostics()) note_action({d.severity, d.code, d.message, {}});
        return refused;
    }
    // Each step is authored against the Document the previous one left, so they share a key and undo as one. The
    // static model goes first: its transformname refers to the transform row that is replaced.
    const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    const Status      status = write_movable_rows(actor_id, key, label);
    if (!status.ok() && session_.commands().undo_depth() != depth) {
        undo();
        session_.commands().discard_redo();
    }
    return status;
}

Status EditorController::write_movable_rows(ActorId actor_id, CommandId key, const std::string& label) {
    const model::Actor* actor = model::find_actor(document(), actor_id);
    if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "The object is no longer in the level.");
    MovableRows rows;
    Status      status = movable_rows(document(), *actor, rows);
    if (!status.ok()) return status;
    const Status done = apply_grouped(change_rows(document(), actor_id, std::move(rows), label), key, label, "make movable");
    for (const Diagnostic& d : done.diagnostics()) status.add(d);
    return status;
}

// Maps saved before a moving part made its import movable (finish_moving_import) can't be exported as they are.
void EditorController::heal_moving_imports(Status& status) {
    std::vector<ActorId> broken;
    for (const model::Actor& actor : document().actors)
        if (moves_as_static_import(document(), actor)) broken.push_back(actor.id);
    if (broken.empty()) return;
    const std::string label = "Repair moving objects";
    const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
    std::size_t       repaired = 0;
    for (const ActorId id : broken) {
        const Status one = write_movable_rows(id, key, label);
        for (const Diagnostic& d : one.diagnostics()) status.add({Severity::Warning, d.code, d.message, {}, {}});
        repaired += one.ok() ? 1 : 0;
    }
    if (repaired == 0) return;
    const std::string notice = "Repaired " + std::to_string(repaired) + (repaired == 1 ? " moving object" : " moving objects")
                               + " an older editor saved with a missing part, so the map can be exported.";
    status.add({Severity::Info, "UI.OPEN.MOVERS_REPAIRED", notice, {}, {}});
    issues_.push_back({Severity::Info, "UI.OPEN.MOVERS_REPAIRED", notice, {}});
}

Status EditorController::make_mover(std::span<const ActorId> ids, Vec3 offset, f32 duration, std::string label, Vec3 turn) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    const auto length_of = [](Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); };
    const f32  turned = length_of(turn);
    if (ids.empty()) return refuse("UI.MOVER.ARGS", "Pick the objects the animated mover moves.");
    if (!std::isfinite(turned) || !std::isfinite(length_of(offset)) || !std::isfinite(duration) || !(duration > 0.0f)) {
        return refuse("UI.MOVER.ARGS", "An animated mover needs finite offset and turn values and a duration above 0 seconds.");
    }
    if (!(length_of(offset) > 0.0f)) {
        if (!(turned > 0.0f)) return refuse("UI.MOVER.ARGS", "An animated mover needs an open offset or a turn other than zero.");
        offset = kMoverTurnPath;
    }
    const f32  length = length_of(offset);
    const Vec3 spin = g_mutant_mover_no_spin ? Vec3{} : Vec3{turn.x / duration, turn.y / duration, turn.z / duration};
    struct Plan {
        ActorId                    id;
        Vec3                       at;
        std::optional<MovableRows> movable;
    };
    std::vector<Plan> plans;
    plans.reserve(ids.size());
    for (const ActorId id : ids) {
        const model::Actor* actor = session_.commands().editor().actor(id);
        if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "An object to move is no longer in the level.");
        Plan plan{id, actor->transform.pos, std::nullopt};
        if (Status refused = mover_check(document(), *actor, plan.movable); !refused.ok()) {
            return refuse(refused.diagnostics().front().code, refused.diagnostics().front().message);
        }
        plans.push_back(std::move(plan));
    }
    const f32 speed = length / duration;
    const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    Status status;
    const auto step = [&](Result<persist::AuthoredCommand> authored) {
        if (!status.ok()) return;
        const Status one = apply_grouped(std::move(authored), key, label, "animated mover");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
    };
    const PublishOnce once(hold_publish_, [this] { publish_changes(); });
    for (Plan& plan : plans) {
        if (std::optional<Diagnostic> moved = unparent_for_mover(document(), plan.id)) {
            step(persist::author_reparent(document(), std::span<const ActorId>(&plan.id, 1), ActorId{0}));
            const model::Actor* now = session_.commands().editor().actor(plan.id);
            if (!status.ok() || now == nullptr) break;
            plan.at = now->transform.pos;
            plan.movable.reset();
            if (Status refused = mover_check(document(), *now, plan.movable); !refused.ok()) {
                for (const Diagnostic& d : refused.diagnostics()) status.add(d);
                break;
            }
            status.add(std::move(*moved));
        }
        MovableRows  rows = std::move(plan.movable).value_or(MovableRows{});
        const model::Actor* now = session_.commands().editor().actor(plan.id);
        const Vec3 open = g_mutant_mover_unmoved ? plan.at : Vec3{plan.at.x + offset.x, plan.at.y + offset.y, plan.at.z + offset.z};
        for (const auto& [name, begin, end] : {std::tuple{kMoverOpen, plan.at, open}, std::tuple{kMoverClose, open, plan.at}}) {
            const Vec3 way = name == kMoverOpen ? spin : Vec3{-spin.x, -spin.y, -spin.z};
            std::optional<model::ComponentInstance> row = platform_row(name, begin, end, speed, way);
            if (!row) {
                status.add({Severity::Blocking, "UI.MOVER.LAYOUT", "The CPlatformCR layout this editor carries lacks a mover field.", {}, {}});
                break;
            }
            const model::ComponentInstance* held = now != nullptr ? model::find_component(*now, kPlatform, name) : nullptr;
            rows.added.push_back(held != nullptr && !g_mutant_mover_bare_replace ? written_over(*held, *row) : std::move(*row));
        }
        step(change_rows(document(), plan.id, std::move(rows), label));
    }
    if (!status.ok() && session_.commands().undo_depth() != depth) {
        undo();
        session_.commands().discard_redo();
    }
    return status;
}

Status EditorController::set_platform_legs(ActorId id, std::span<const PlatformLeg> legs, std::span<const Symbol64> drop, std::string label) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    const model::Actor* actor = session_.commands().editor().actor(id);
    if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "The object to move is no longer in the level.");
    if (legs.empty()) return refuse("UI.MOVER.ARGS", "A mover needs at least one platform row.");
    for (const PlatformLeg& leg : legs) {
        if (!std::isfinite(leg.speed) || !(leg.speed > 0.0f)) return refuse("UI.MOVER.ARGS", "Every platform row needs a speed above 0.");
    }
    std::optional<MovableRows> movable;
    if (Status refused = mover_check(document(), *actor, movable); !refused.ok()) {
        return refuse(refused.diagnostics().front().code, refused.diagnostics().front().message);
    }
    const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    Status status;
    const auto step = [&](Result<persist::AuthoredCommand> authored) {
        if (!status.ok()) return;
        const Status one = apply_grouped(std::move(authored), key, label, "mover path");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
    };
    if (std::optional<Diagnostic> moved = unparent_for_mover(document(), id)) {
        step(persist::author_reparent(document(), std::span<const ActorId>(&id, 1), ActorId{0}));
        const model::Actor* now = session_.commands().editor().actor(id);
        movable.reset();
        if (status.ok() && now != nullptr) {
            if (Status refused = mover_check(document(), *now, movable); !refused.ok()) {
                for (const Diagnostic& d : refused.diagnostics()) status.add(d);
            }
        }
        if (status.ok()) status.add(std::move(*moved));
    }
    MovableRows         rows = std::move(movable).value_or(MovableRows{});
    const model::Actor* now = session_.commands().editor().actor(id);
    for (const Symbol64 name : drop) {
        if (now != nullptr && model::find_component(*now, kPlatform, name) != nullptr) rows.removed.emplace_back(kPlatform, name);
    }
    const std::optional<FieldId> stops = model::physics::field_id("CPlatformCRWin10", "update.disableonend");
    for (const PlatformLeg& leg : legs) {
        std::optional<model::ComponentInstance> row = platform_row(leg.name, leg.begin, leg.end, leg.speed, {});
        if (!row || !stops) {
            status.add({Severity::Blocking, "UI.MOVER.LAYOUT", "The CPlatformCR layout this editor carries lacks a mover field.", {}, {}});
            break;
        }
        if (g_mutant_path_no_stop) {
            std::ranges::find(row->fields, *stops, &std::pair<FieldId, model::FieldValue>::first)->second.v = u32{0};
        }
        const model::ComponentInstance* held = now != nullptr ? model::find_component(*now, kPlatform, leg.name) : nullptr;
        rows.added.push_back(held != nullptr ? written_over(*held, *row) : std::move(*row));
    }
    step(change_rows(document(), id, std::move(rows), label));
    if (!status.ok() && session_.commands().undo_depth() != depth) {
        undo();
        session_.commands().discard_redo();
    }
    return status;
}

Status EditorController::remove_component(ActorId actor_id, int component_index, std::string label) {
    const model::Actor* actor = session_.commands().editor().actor(actor_id);
    if (actor == nullptr || component_index < 0 || static_cast<std::size_t>(component_index) >= actor->components.size()) {
        return refuse("UI.EDIT.NO_ACTOR", "The component is no longer in the level.");
    }
    const model::ComponentInstance& target = actor->components[static_cast<std::size_t>(component_index)];
    return apply_authored(persist::author_remove_component(document(), actor_id, target.system, target.instance_name, label),
                          "remove component");
}

void EditorController::preview_component_fields(std::span<const FieldWrite> writes) {
    component_preview_.assign(writes.begin(), writes.end());
}

void EditorController::cancel_component_preview() { component_preview_.clear(); }

Status EditorController::submit_command(persist::AuthoredCommand command, std::string label) {
    return apply_authored(Result<persist::AuthoredCommand>(std::move(command)), label);
}

Status EditorController::refuse(std::string code, std::string message) {
    note_action({Severity::Blocking, code, message, {}});
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

Status EditorController::refuse_locked() {
    return refuse("UI.EDIT.AGENT_APPLYING", "The agent is applying a batch; edits wait until it finishes or you cancel it.");
}

Status EditorController::apply_authored(Result<persist::AuthoredCommand> authored,
                                        std::string_view what) {
    if (!session_.is_open()) {
        return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    }
    if (!authored.ok()) {
        Status status;
        for (const Diagnostic& d : authored.diagnostics()) {
            note_action({d.severity, d.code, d.message, {}});
            status.add(d);
        }
        if (status.ok()) {
            return refuse("UI.EDIT.EMPTY", "The " + std::string(what) + " produced no edit.");
        }
        return status;
    }
    Status status = apply_to_session(std::move(authored));
    if (!hold_publish_) publish_changes();
    return status;
}

namespace {

std::function<const model::MeshBody*(ResourceId)> mesh_resolver(const model::Document& doc) {
    return [&doc](ResourceId id) -> const model::MeshBody* {
        const model::Resource* r = model::find_resource(doc, id);
        return r != nullptr ? std::get_if<model::MeshBody>(&r->body) : nullptr;
    };
}

// The object the author placed this mesh as, by the name the hierarchy shows, as the export names it. A cut or Keep both
// copy is placed only when its edit finishes, so it is named by the object placing the mesh whose bands it shares.
std::string placed_object(const model::Document& doc, ResourceNameHash mesh, const model::MeshBody& body) {
    const std::optional<FieldId> asset = codecs::record_field_id(codecs::static_instance_system(), "asset");
    if (!asset) return "The imported model";
    const auto placing = [&](ResourceNameHash placed) -> const model::Actor* {
        for (const model::Actor& actor : doc.actors) {
            for (const model::ComponentInstance& comp : actor.components) {
                if (comp.system != codecs::static_instance_system()) continue;
                for (const auto& [field, value] : comp.fields) {
                    const Symbol64* named = field == *asset ? std::get_if<Symbol64>(&value.v) : nullptr;
                    if (named != nullptr && static_cast<u64>(*named) == static_cast<u64>(placed)) return &actor;
                }
            }
        }
        return nullptr;
    };
    const model::Actor* actor = placing(mesh);
    const auto shares_a_band = [&](const model::MeshBody& other) {
        return std::ranges::any_of(other.lod_tiers, [&](const model::MeshLodBand& band) {
            return band.mesh != ResourceId{} && std::ranges::any_of(body.lod_tiers, [&](const model::MeshLodBand& mine) { return mine.mesh == band.mesh; });
        });
    };
    for (auto r = doc.resources.begin(); actor == nullptr && r != doc.resources.end(); ++r) {
        const auto* other = std::get_if<model::MeshBody>(&r->body);
        if (other != nullptr && r->name != mesh && shares_a_band(*other)) actor = placing(r->name);
    }
    return actor != nullptr ? "'" + shown_object_name(*actor) + "'" : "The imported model";
}

}  // namespace

bool g_mutant_lod_parts_check_skips_new_meshes = false;

Status EditorController::apply_to_session(Result<persist::AuthoredCommand> authored) {
    // Every resource write mints a generation, so a mesh above this one was written by this edit, a new copy included.
    const u64 written_after = session_.commands().mint_generation();
    std::set<u64> existed;
    if (g_mutant_lod_parts_check_skips_new_meshes) {
        for (const model::Resource& r : document().resources) existed.insert(static_cast<u64>(r.name));
    }
    const std::size_t known = session_.commands().diagnostics().size();
    const std::size_t depth_before = session_.commands().undo_depth();
    // An applied edit's own warnings (a copy that gets no shapes, ...) are the user's to read.
    Status status;
    if (authored.has_value()) {
        for (const Diagnostic& d : authored.diagnostics()) {
            if (d.severity == Severity::Info) status.add(d);   // a table brought in from another level, ...
            if (d.severity != Severity::Warning) continue;
            note_action({d.severity, d.code, d.message, {}});
            status.add(d);
        }
    }
    if (!session_.apply(std::move(authored)) && session_.edit_locked()) return refuse_locked();
    if (session_.commands().undo_depth() != depth_before) {   // a new branch
        label_redo_.clear();
        rule_redo_.clear();
    }
    // A near level split into rows is drawn from rows an edit never reaches, so a mesh this edit wrote with those rows and
    // a stale stamp (an edit in place, or a cut or Keep both copy) is refused here; the export refuses the same as a backstop.
    for (const model::Resource& mesh : document().resources) {
        const auto* body = std::get_if<model::MeshBody>(&mesh.body);
        if (body == nullptr || body->lod_tiers.empty() || body->lod_tiers.front().from_m != 0.0f) continue;
        if (session_.commands().resource_generation({model::ResourceKind::Mesh, mesh.name}) <= written_after) continue;
        if (g_mutant_lod_parts_check_skips_new_meshes && !existed.contains(static_cast<u64>(mesh.name))) continue;
        if (codecs::split_near_level_parts(*body, mesh_resolver(document())) > 0) continue;   // restamped by a re-import
        const auto near_rows = static_cast<std::size_t>(std::ranges::count_if(body->lod_tiers, [](const model::MeshLodBand& b) { return b.from_m == 0.0f; }));
        const std::string message = placed_object(document(), mesh.name, *body) + " is one object in " + std::to_string(near_rows + 1)
                                    + " parts, because it has more than 65,535 points, and this edit would change its first "
                                      "part only, so the other parts would draw unedited. Nothing was changed. To change its "
                                      "shape, edit the model file and re-import it, or re-import it without Keep levels of "
                                      "detail: each part is then its own object and takes edits.";
        const bool own_step = session_.commands().undo_depth() > depth_before || depth_before == 0;
        session_.drop_last_command(own_step ? depth_before : depth_before - 1);
        note_action({Severity::Blocking, "UI.EDIT.LOD_PARTS", message, {}});
        Status refused;
        refused.add({Severity::Blocking, "UI.EDIT.LOD_PARTS", message, {}, {}});
        return refused;
    }
    const std::span<const Diagnostic> diagnostics = session_.commands().diagnostics();
    for (std::size_t i = std::min(known, diagnostics.size()); i < diagnostics.size(); ++i) {
        const Diagnostic& d = diagnostics[i];
        if (d.severity == Severity::Info) continue;
        note_action({d.severity, d.code, "The edit was refused: " + d.message, {}});
        status.add(d);
    }
    return status;
}

namespace {

Status blocked(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

}  // namespace

namespace {
// The collision fields are u32 and u64; FieldValue's variant has no operator== of its own.
bool same_scalar(const model::FieldValue& a, const model::FieldValue& b) {
    if (const u32* x = std::get_if<u32>(&a.v)) return std::get_if<u32>(&b.v) != nullptr && *x == std::get<u32>(b.v);
    if (const u64* x = std::get_if<u64>(&a.v)) return std::get_if<u64>(&b.v) != nullptr && *x == std::get<u64>(b.v);
    return false;
}
}  // namespace

Status EditorController::set_collision(std::span<const ActorId> ids, codecs::CollisionPreset preset) {
    if (codecs::collision_preset_spec(static_cast<u32>(preset)) == nullptr) {
        return blocked("UI.COLLISION.PRESET", "That collision setting does not exist; nothing was changed.");
    }
    const CollisionFieldEdit edit{codecs::collision_preset_field(),
                                  model::FieldValue{registry::ValueKind::U32, static_cast<u32>(preset)}};
    return author_collision(ids, {&edit, 1}, "Collision");
}

Status EditorController::set_collision_custom(std::span<const ActorId> ids, const codecs::BodyFilter& filter) {
    const auto word = [](u32 v) { return model::FieldValue{registry::ValueKind::U32, v}; };
    const CollisionFieldEdit edits[] = {
        {codecs::collision_preset_field(), word(static_cast<u32>(codecs::CollisionPreset::Custom))},
        {codecs::collision_custom_field(0), word(filter.flags)},
        {codecs::collision_custom_field(1), word(filter.type_mask)},
        {codecs::collision_custom_field(2), word(filter.exclusion)},
    };
    return author_collision(ids, edits, "Collision");
}

Status EditorController::set_collision_surface(std::span<const ActorId> ids, u64 surface) {
    const CollisionFieldEdit edit{codecs::collision_surface_field(), model::FieldValue{registry::ValueKind::U64, surface}};
    return author_collision(ids, {&edit, 1}, "Surface type");
}

Status EditorController::set_collision_shape(std::span<const ActorId> ids, codecs::CollisionShape shape) {
    if (static_cast<u32>(shape) > static_cast<u32>(codecs::CollisionShape::Simplified)) {
        return blocked("UI.COLLISION.SHAPE", "That collision shape does not exist; nothing was changed.");
    }
    const CollisionFieldEdit edit{codecs::collision_shape_field(),
                                  model::FieldValue{registry::ValueKind::U32, static_cast<u32>(shape)}};
    return author_collision(ids, {&edit, 1}, "Collision shape");
}

Status EditorController::author_collision(std::span<const ActorId> ids, std::span<const CollisionFieldEdit> edits,
                                          std::string_view label, CommandId join) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    Result<codecs::CollisionIndex> index = codecs::CollisionIndex::build(session_.document());
    if (!index.has_value()) {
        return blocked("UI.COLLISION.MODEL", "The level's collision data could not be read, so nothing was changed.");
    }
    std::vector<persist::AuthoredCommand> parts;
    for (ActorId id : ids) {
        const model::Actor* actor = session_.commands().editor().actor(id);
        if (actor == nullptr) continue;
        const codecs::ActorCollision collision = index.value().of(*actor);
        if (collision.component == nullptr) continue;
        if (Status failed = collision_parts(*actor, collision, edits, label, parts); !failed.ok()) return failed;
    }
    if (parts.empty()) return {};
    // Always a compound: a lone field edit would coalesce with the previous pick of the same field, and
    // each pick in the panel is its own undo step.
    return apply_grouped(persist::author_compound(std::move(parts), std::string(label)), join, std::string(label), "collision edit");
}

Status EditorController::collision_parts(const model::Actor& actor, const codecs::ActorCollision& collision,
                                         std::span<const CollisionFieldEdit> edits, std::string_view label,
                                         std::vector<persist::AuthoredCommand>& parts) {
    const model::ComponentInstance& comp = *collision.component;
    for (const auto& [field, next] : edits) {
        const bool surface = field == codecs::collision_surface_field();
        if (surface && !collision.surface) continue;   // a stock prop keeps the surface its level baked
        if (field == codecs::collision_shape_field() && collision.source != codecs::CollisionSource::Imported
            && collision.source != codecs::CollisionSource::Carried) {
            continue;   // only collision generated from a model has a shape to choose
        }
        // A field is absent until its first edit; undo writes back what it stood for: the shipped
        // surface, "as shipped" for the preset, and 0 for a Custom word.
        model::FieldValue previous = surface ? model::FieldValue{registry::ValueKind::U64, *collision.surface}
                                   : field == codecs::collision_preset_field()
                                       ? model::FieldValue{registry::ValueKind::U32, codecs::kCollisionAsShipped}
                                       : model::FieldValue{registry::ValueKind::U32, 0u};
        for (const auto& [f, v] : comp.fields) {
            if (f == field) previous = v;
        }
        if (previous.kind != next.kind || same_scalar(previous, next)) continue;
        Result<persist::AuthoredCommand> authored = persist::author_set_field(
            actor.id, actor.nodeid, comp.system, comp.instance_name, field, next, previous, std::string(label));
        if (!authored.ok()) return apply_authored(std::move(authored), "collision edit");
        parts.push_back(std::move(authored.value()));
    }
    return {};
}

Status EditorController::set_surface_grabbable(std::span<const ActorId> ids, bool grabbable) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    Result<codecs::CollisionIndex> index = codecs::CollisionIndex::build(session_.document());
    if (!index.has_value()) {
        return blocked("UI.COLLISION.MODEL", "The level's collision data could not be read, so nothing was changed.");
    }
    const std::string label = grabbable ? "Make grabbable" : "Make not grabbable";
    const auto word = [](u32 v) { return model::FieldValue{registry::ValueKind::U32, v}; };
    std::vector<persist::AuthoredCommand> parts;
    bool owns_collision = false;
    for (ActorId id : ids) {
        const model::Actor* actor = session_.commands().editor().actor(id);
        if (actor == nullptr) continue;
        const codecs::ActorCollision collision = index.value().of(*actor);
        const codecs::GrabEdit plan = codecs::plan_grab_edit(collision, grabbable);
        owns_collision = owns_collision || plan.outcome != codecs::GrabEditOutcome::NoCollision;
        switch (plan.outcome) {
            case codecs::GrabEditOutcome::NoCollision:
            case codecs::GrabEditOutcome::Already: continue;
            case codecs::GrabEditOutcome::MixedBodies:
                return blocked("UI.GRAB.MIXED", "\"" + shown_object_name(*actor) + "\" ships in level bodies with different collision words, so "
                               "there is no one stock form to switch it to. Pick a Collision setting for it first. Nothing was changed.");
            case codecs::GrabEditOutcome::NoStockTwin:
                return blocked("UI.GRAB.NO_STOCK_FORM", "No shipped level surface has \"" + shown_object_name(*actor) + "\"'s collision with grabbing "
                               + std::string(grabbable ? "on" : "off") + ". Pick Solid or Walk-through in its Collision setting "
                               "first. Nothing was changed.");
            case codecs::GrabEditOutcome::Write: break;
        }
        std::vector<CollisionFieldEdit> edits{{codecs::collision_preset_field(), word(static_cast<u32>(plan.preset))}};
        if (plan.preset == codecs::CollisionPreset::Custom) {
            edits.push_back({codecs::collision_custom_field(0), word(plan.filter.flags)});
            edits.push_back({codecs::collision_custom_field(1), word(plan.filter.type_mask)});
            edits.push_back({codecs::collision_custom_field(2), word(plan.filter.exclusion)});
        }
        if (Status failed = collision_parts(*actor, collision, edits, label, parts); !failed.ok()) return failed;
    }
    if (!owns_collision) {
        return blocked("UI.GRAB.NO_COLLISION", "None of the selected objects is a level surface with collision; nothing was changed.");
    }
    if (parts.empty()) return {};
    return apply_grouped(persist::author_compound(std::move(parts), label), {}, label, "grab edit");
}

Status EditorController::set_physics(std::span<const ActorId> ids, model::physics::Knob knob, f32 value) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (std::optional<std::string> problem = model::physics::range_problem(knob, value)) {
        const std::optional<ActorId> first = ids.empty() ? std::nullopt : std::optional<ActorId>(ids.front());
        note_action({Severity::Blocking, "UI.PHYSICS.RANGE", *problem + " Nothing was changed.", first});
        return blocked("UI.PHYSICS.RANGE", *problem + " Nothing was changed.");
    }
    std::vector<std::pair<ActorId, f32>> targets;
    targets.reserve(ids.size());
    for (ActorId id : ids) targets.emplace_back(id, value);
    std::vector<persist::AuthoredCommand> parts;
    if (Status failed = author_physics(targets, knob, parts); !failed.ok()) return failed;
    return commit_physics(std::move(parts), knob);
}

Status EditorController::reset_physics(std::span<const ActorId> ids, model::physics::Knob knob) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    // Stock initmass is a placeholder, not the body's mass: resetting Mass must also restore the
    // override bit, or the object keeps weighing the placeholder.
    std::vector<model::physics::Knob> knobs{knob};
    if (knob == model::physics::Knob::Mass) knobs.push_back(model::physics::Knob::MassOverride);
    const PhysicsStock& stock = physics_stock();
    std::vector<persist::AuthoredCommand> parts;
    for (model::physics::Knob k : knobs) {
        std::vector<std::pair<ActorId, f32>> targets;
        for (ActorId id : ids) {
            const model::Actor* actor = session_.commands().editor().actor(id);
            if (actor == nullptr) continue;
            if (const std::optional<f32> v = stock.value(actor->nodeid, k)) targets.emplace_back(id, *v);
        }
        if (Status failed = author_physics(targets, k, parts); !failed.ok()) return failed;
    }
    return commit_physics(std::move(parts), knob);
}

Status EditorController::author_physics(std::span<const std::pair<ActorId, f32>> targets, model::physics::Knob knob,
                                        std::vector<persist::AuthoredCommand>& parts) {
    const model::physics::KnobSpec& spec = model::physics::spec(knob);
    const std::optional<FieldId> field = model::physics::field_id(spec.type_name, spec.field);
    if (!field) return blocked("UI.PHYSICS.NO_FIELD", "The physics tables are not registered; nothing was changed.");
    for (const auto& [id, value] : targets) {
        const model::Actor* actor = session_.commands().editor().actor(id);
        const model::ComponentInstance* row = actor != nullptr ? model::physics::knob_row(*actor, knob) : nullptr;
        if (row == nullptr) continue;
        std::optional<model::FieldValue> next = model::physics::knob_field_value(*row, knob, value);
        const model::FieldValue* previous = nullptr;
        for (const auto& [fid, v] : row->fields) {
            if (fid == *field) previous = &v;
        }
        const f32 wanted = spec.flag_bit != 0 && value != 0.f ? 1.f : value;
        if (!next || previous == nullptr || model::physics::knob_value(*actor, knob) == wanted) continue;
        Result<persist::AuthoredCommand> authored = persist::author_set_field(
            actor->id, actor->nodeid, row->system, row->instance_name, *field, std::move(*next), *previous,
            std::string(spec.label));
        if (!authored.ok()) return apply_authored(std::move(authored), "physics edit");
        parts.push_back(std::move(authored.value()));
    }
    return {};
}

Status EditorController::commit_physics(std::vector<persist::AuthoredCommand> parts, model::physics::Knob knob) {
    if (parts.empty()) return {};
    if (parts.size() == 1) return apply_authored(Result<persist::AuthoredCommand>(std::move(parts.front())), "physics edit");
    return apply_authored(persist::author_compound(std::move(parts), std::string(model::physics::spec(knob).label)),
                          "physics edit");
}

const PhysicsStock& EditorController::physics_stock() {
    if (!physics_stock_ || physics_stock_generation_ != generation_) {
        physics_stock_ = PhysicsStock::load(session_.corpus(), session_.settings().level_name);
        physics_stock_generation_ = generation_;
    }
    return *physics_stock_;
}

const model::Resource* EditorController::look_resource() const noexcept {
    for (const model::Resource& resource : document().resources) {
        if (resource.kind == model::ResourceKind::PostProcessSettings) return &resource;
    }
    return nullptr;
}

Status EditorController::commit_inspector_text(const InspectorRow& row, std::string_view text,
                                               ActorId actor_id, int component_index) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::string typed(text);
    if (typed == row.value) return {};

    if (row.kind == RowKind::Look) {
        const model::Resource* resource = look_resource();
        const auto* body = resource == nullptr ? nullptr
                                               : std::get_if<model::PostProcessBody>(&resource->body);
        if (body == nullptr) return blocked("UI.EDIT.NO_LOOK", "This level has no look to edit.");
        std::vector<u8> edited;
        std::string     error;
        if (!edit_look(body->raw, row.label, typed, edited, error, &session_.names())) {
            return blocked("UI.EDIT.UNPARSEABLE", error + " The value is unchanged.");
        }
        return apply_authored(persist::author_set_resource_body(
                                  resource->id, resource->name,
                                  model::PostProcessBody{std::move(edited), body->layout},
                                  model::PostProcessBody{body->raw, body->layout}, row.label),
                              "look edit");
    }

    const model::Actor* actor = session_.commands().editor().actor(actor_id);
    if (actor == nullptr) return blocked("UI.EDIT.NO_ACTOR", "Select an object first.");

    if (row.kind == RowKind::Transform) {
        Vec3 position{};
        if (!parse_vec3(typed, position)) {
            return blocked("UI.EDIT.UNPARSEABLE", "That is not three numbers. The position is unchanged.");
        }
        Trs next = actor->transform;
        next.pos = position;
        const ActorNameHash nodeid = actor->nodeid;
        return commit_moves({{actor->id, actor->transform, next}}, std::span(&nodeid, 1), "Move");
    }

    if (row.kind != RowKind::Field || component_index < 0 ||
        static_cast<std::size_t>(component_index) >= actor->components.size()) {
        return blocked("UI.EDIT.NOT_EDITABLE", "This row cannot be edited.");
    }
    const model::ComponentInstance& comp = actor->components[static_cast<std::size_t>(component_index)];
    const model::FieldValue* previous = nullptr;
    for (const auto& field : comp.fields) {
        if (field.first == row.field) previous = &field.second;
    }
    if (previous == nullptr) return blocked("UI.EDIT.NO_FIELD", "The component does not carry this field.");
    model::FieldValue next;
    if (!parse_value(row.value_kind, typed, next, &session_.names())) {
        return blocked("UI.EDIT.UNPARSEABLE",
                       row.value_kind == registry::ValueKind::Sym
                           ? "That is not a name this build knows. The field is unchanged."
                           : "That value does not parse as this field's type. The field is unchanged.");
    }
    return apply_authored(persist::author_set_field(actor->id, actor->nodeid, comp.system,
                                                    comp.instance_name, row.field, std::move(next),
                                                    *previous, row.label),
                          "field edit");
}

namespace {

// One gesture applied as several commands (a paste: an add per copy, then the parent links; an
// import: an add per part); sharing a coalesce key makes the command stack keep them as ONE undo
// entry, and the session journals them as one group.
class GroupedStep final : public model::Command {
public:
    GroupedStep(std::unique_ptr<model::Command> inner, CommandId key, std::string label)
        : inner_(std::move(inner)), key_(key), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { inner_->apply(e); }
    void        revert(model::DocumentEditor& e) override { inner_->revert(e); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return key_; }
    std::size_t approx_bytes() const override { return inner_->approx_bytes() + label_.size(); }

private:
    std::unique_ptr<model::Command> inner_;
    CommandId                       key_;
    std::string                     label_;
};

}  // namespace

// "Only the selected props" (MATERIALS_SPLITTER §6.2). The props among the selection that draw `ref` are made unique,
// which gives each its own model copy drawing a material copy; `edit` then changes those copies, so no other prop
// changes. The make unique joins the open material gesture's key (or one opened here), so the whole change is one
// undo entry; a failed edit takes back what this call wrote.
u64 EditorController::edit_base_of(u64 material) const {
    for (const model::Resource& r : document().resources) {
        if (r.kind != model::ResourceKind::MaterialEdit || static_cast<u64>(r.name) != material) continue;
        if (const auto* edit_body = std::get_if<model::MaterialEditBody>(&r.body)) return static_cast<u64>(edit_body->base);
    }
    return material;
}

namespace {
// The model an object can draw its own copy of: a static prop's, or an import made movable.
std::optional<u64> copyable_model(const model::Document& doc, const model::Actor& actor) {
    if (const std::optional<u64> model = importers::static_model_of(actor)) return model;
    return imported_movable_model(doc, actor);
}
}  // namespace

std::vector<ActorId> EditorController::static_users_of(const codecs::MaterialRef& ref, std::span<const ActorId> actors) const {
    const u64 base = edit_base_of(ref.stock);
    std::vector<ActorId> users;
    std::unordered_map<u64, bool> draws_it;   // by model: a selection of copies shares a few
    const auto draws = [&](const model::Actor& actor) {
        const std::optional<u64> model = copyable_model(document(), actor);
        if (!model) return false;
        const auto [known, fresh] = draws_it.try_emplace(*model, false);
        // A prop already drawing a copy of the same material counts: mid-gesture the selection draws the copy made
        // by the gesture's first step.
        if (fresh) known->second = std::ranges::any_of(materials_drawn(*model), [&](u64 material) { return material == ref.stock || edit_base_of(material) == base; });
        return known->second;
    };
    if (actors.size() == 1) {
        const model::Actor* actor = model::find_actor(document(), actors.front());
        if (actor != nullptr && draws(*actor)) users.push_back(actors.front());
        return users;
    }
    std::unordered_map<u32, const model::Actor*> found;
    for (const ActorId id : actors) found.emplace(static_cast<u32>(id), nullptr);
    for (const model::Actor& actor : document().actors)
        if (const auto at = found.find(static_cast<u32>(actor.id)); at != found.end()) at->second = &actor;
    for (const ActorId id : actors) {
        const model::Actor* actor = found.at(static_cast<u32>(id));
        if (actor != nullptr && draws(*actor)) users.push_back(id);
    }
    return users;
}

Status EditorController::only_selected_refusal(const codecs::MaterialRef& ref, std::span<const ActorId> actors) const {
    check_material_cache();
    if (!static_users_of(ref, actors).empty()) return {};
    const bool movable = std::ranges::any_of(actors, [this](ActorId id) {
        const model::Actor* actor = model::find_actor(document(), id);
        return actor != nullptr && !copyable_model(document(), *actor);
    });
    const std::string what = "\"" + material_display_name(ref.stock) + "\"";
    Status refused;
    if (movable) {
        refused.add({Severity::Blocking, "MAT.SCOPE.MOVABLE",
                     "None of the selected static props draws " + what + ", and a movable object shares its materials with every object of its kind, "
                     "so it can't be changed for the selected ones alone. Choose \"Every prop that shares it\" to change them all.", {}, {}});
    } else {
        refused.add({Severity::Blocking, "MAT.SCOPE.NO_USER", "None of the selected props draws " + what + ", so there is nothing to change for them alone.", {}, {}});
    }
    return refused;
}

std::vector<u64> EditorController::shared_only_materials(std::span<const PanelMaterial> materials, std::span<const ActorId> actors) const {
    check_material_cache();
    std::unordered_set<u32> selected;
    for (const ActorId id : actors) selected.insert(static_cast<u32>(id));
    std::unordered_set<u64> models, can_split;   // can_split: by the material a copy was made from, as static_users_of compares
    for (const model::Actor& actor : document().actors) {
        if (!selected.contains(static_cast<u32>(actor.id))) continue;
        const std::optional<u64> model = copyable_model(document(), actor);
        if (!model || !models.insert(*model).second) continue;
        for (const u64 material : materials_drawn(*model)) can_split.insert(edit_base_of(material));
    }
    std::vector<u64> shared;
    for (const PanelMaterial& pm : materials)
        if (!can_split.contains(edit_base_of(pm.ref.stock))) shared.push_back(pm.ref.stock);
    return shared;
}

Status EditorController::edit_selected_copies(const codecs::MaterialRef& ref, const std::string& step,
                                              const std::function<Status(const codecs::MaterialRef&)>& edit) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    check_material_cache();
    const u64 base = edit_base_of(ref.stock);
    const std::vector<ActorId> users = static_users_of(ref, selection().actors());
    if (users.empty()) {
        const Status refused = only_selected_refusal(ref, selection().actors());
        const Diagnostic& why = refused.diagnostics().front();
        if (g_mutant_scope_movable_ok && why.code == "MAT.SCOPE.MOVABLE") return {};
        return refuse(why.code, why.message);
    }

    const bool opened = !material_edit_open();
    if (opened) begin_material_edit();
    const std::size_t depth = session_.commands().undo_depth();
    // A copy draws its materials in the order its model did, so where `ref` stood is where its copy stands.
    std::vector<std::vector<std::size_t>> places;
    for (const ActorId id : users) {
        const std::vector<u64>    drawn = materials_drawn(*copyable_model(document(), *model::find_actor(document(), id)));
        const bool                itself = std::ranges::find(drawn, ref.stock) != drawn.end();
        std::vector<std::size_t>& at = places.emplace_back();
        for (std::size_t i = 0; i < drawn.size(); ++i)
            if (itself ? drawn[i] == ref.stock : edit_base_of(drawn[i]) == base) at.push_back(i);
    }
    Status result = make_props_unique(users, material_edit_key_, step);
    if (result.ok()) {
        check_material_cache();
        std::vector<u64> copies;
        for (std::size_t u = 0; u < users.size(); ++u) {
            const std::vector<u64> drawn = materials_drawn(*copyable_model(document(), *model::find_actor(document(), users[u])));
            for (const std::size_t i : places[u])
                if (i < drawn.size() && std::ranges::find(copies, drawn[i]) == copies.end()) copies.push_back(drawn[i]);
        }
        if (copies.empty()) result.add({Severity::Blocking, "MAT.SCOPE.NO_COPY", "The selected props were made unique but draw no copy of this material.", {}, {}});
        for (const u64 copy : copies) {
            const Status edited = edit(codecs::MaterialRef{copy, std::nullopt});
            for (const Diagnostic& d : edited.diagnostics()) result.add(d);
            if (!edited.ok()) break;
        }
        if (!result.ok() && opened && session_.commands().undo_depth() != depth) {
            session_.commands().undo();
            publish_changes();
        }
    }
    if (opened) end_material_edit();
    return result;
}

std::vector<ActorId> EditorController::props_drawing_copies_of(u64 base) const {
    std::vector<ActorId> out;
    if (!session_.is_open()) return out;
    std::vector<u64> copies;
    for (const model::Resource& r : document().resources) {
        const auto* edit = r.kind == model::ResourceKind::MaterialEdit ? std::get_if<model::MaterialEditBody>(&r.body) : nullptr;
        if (edit != nullptr && static_cast<u64>(edit->base) == base && static_cast<u64>(r.name) != base) copies.push_back(static_cast<u64>(r.name));
    }
    if (copies.empty()) return out;
    for (const model::Actor& actor : document().actors) {
        const std::optional<u64> model = importers::static_model_of(actor);
        if (model && std::ranges::any_of(materials_drawn(*model), [&](u64 m) { return std::ranges::find(copies, m) != copies.end(); })) out.push_back(actor.id);
    }
    return out;
}

Status EditorController::apply_grouped(Result<persist::AuthoredCommand> authored, CommandId key, const std::string& label,
                                       std::string_view what) {
    if (key != CommandId{} && authored.has_value()) {
        authored.value().command = std::make_unique<GroupedStep>(std::move(authored.value().command), key, label);
    }
    return apply_authored(std::move(authored), what);
}

namespace {

class AddImportResources final : public model::BulkTransaction {
public:
    struct Entry {
        model::ResourceKind  kind{};
        ResourceNameHash     name{};
        model::ModelFragment body;
        std::vector<u64>     refs;   // texture names per binding, or material names per submesh
        std::vector<u64>     lod_refs;   // a mesh's band mesh names, per lod_tiers entry
    };
    // `known`: resources the entries may name that the Document already holds (a re-import's shared textures).
    explicit AddImportResources(std::vector<Entry> entries, std::unordered_map<u64, ResourceId> known = {})
        : entries_(std::move(entries)), known_(std::move(known)) {}

    // In order: textures, then the materials that bind them, then the meshes that name those.
    bool step(model::DocumentEditor& editor, std::chrono::milliseconds) override {
        std::unordered_map<u64, ResourceId> id_of = std::move(known_);
        const auto resolve = [&](u64 name) {
            const auto found = id_of.find(name);
            return found == id_of.end() ? ResourceId{0} : found->second;
        };
        std::vector<ResourceId> ids;
        ids.reserve(entries_.size());
        for (const Entry& e : entries_) {
            ids.push_back(editor.create_resource(e.kind, e.name));
            if (static_cast<u32>(ids.back()) != 0) id_of.emplace(static_cast<u64>(e.name), ids.back());
        }
        for (std::size_t k = 0; k < entries_.size(); ++k) {
            Entry& e = entries_[k];
            const ResourceId id = ids[k];
            if (static_cast<u32>(id) == 0) continue;
            if (auto* material = std::get_if<model::MaterialBody>(&e.body)) {
                for (std::size_t i = 0; i < material->bindings.size() && i < e.refs.size(); ++i) material->bindings[i].texture = resolve(e.refs[i]);
            } else if (auto* mesh = std::get_if<model::MeshBody>(&e.body)) {
                for (std::size_t i = 0; i < mesh->submeshes.size() && i < e.refs.size(); ++i) mesh->submeshes[i].material = resolve(e.refs[i]);
                for (std::size_t i = 0; i < mesh->lod_tiers.size() && i < e.lod_refs.size(); ++i) mesh->lod_tiers[i].mesh = resolve(e.lod_refs[i]);
            }
            editor.set_resource_body(id, std::move(e.body));
        }
        return false;
    }
    void abort(model::DocumentEditor&) override {}

private:
    std::vector<Entry> entries_;
    std::unordered_map<u64, ResourceId> known_;
};

const model::Resource* resource_named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    const auto found = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return r.kind == kind && static_cast<u64>(r.name) == name; });
    return found != doc.resources.end() ? &*found : nullptr;
}

}  // namespace

struct EditorController::ImportMaterialSet {
    std::vector<AddImportResources::Entry>              entries;   // the textures the materials bind, then the materials
    std::vector<u64>                                    material_names;   // by materials index
    std::vector<std::optional<importers::ShadersetRow>> family_of;        // the stock family each was bound to
    std::unordered_map<u64, u64>                        exported_slots;   // material resource -> the game material its name gives
    Status                                              notes;
};

// The level's shadersets and the bytes of those read lately: a question about thousands of objects asks for the same few.
struct EditorController::ShadersetFiles {
    static constexpr std::size_t kMostBytes = std::size_t{96} << 20;

    CorpusShaderSetProvider                  provider;
    std::unordered_map<u64, std::vector<u8>> kept;
    std::size_t                              kept_bytes{};
};

EditorController::ShadersetFiles& EditorController::shaderset_files() const {
    if (!shadersets_ || shadersets_level_ != session_.settings().level_name) {
        shadersets_ = std::make_shared<ShadersetFiles>(CorpusShaderSetProvider(session_.corpus(), session_.settings().level_name));
        shadersets_level_ = session_.settings().level_name;
    }
    return *shadersets_;
}

std::optional<std::filesystem::path> EditorController::unread_shaderset(u64 shaderset) const {
    ShadersetFiles& files = shaderset_files();
    return files.kept.contains(shaderset) ? std::nullopt : files.provider.file_of(static_cast<Symbol64>(shaderset));
}

void EditorController::keep_shaderset(u64 shaderset, std::vector<u8> bytes) const {
    ShadersetFiles& files = shaderset_files();
    if (files.kept.contains(shaderset)) return;
    if (files.kept_bytes + bytes.size() > ShadersetFiles::kMostBytes) {
        files.kept.clear();
        files.kept_bytes = 0;
    }
    files.kept_bytes += bytes.size();
    files.kept.emplace(shaderset, std::move(bytes));
}

const std::vector<u8>* EditorController::kept_shaderset(u64 shaderset) const {
    if (!session_.is_open()) return nullptr;
    ShadersetFiles& files = shaderset_files();
    if (const auto at = files.kept.find(shaderset); at != files.kept.end()) return &at->second;
    std::vector<u8> bytes;
    if (!files.provider.fetch_shaderset(static_cast<Symbol64>(shaderset), bytes)) return nullptr;
    keep_shaderset(shaderset, std::move(bytes));
    return &files.kept.at(shaderset);
}

bool EditorController::shaderset_bytes(u64 shaderset, std::vector<u8>& out) const {
    const std::vector<u8>* bytes = kept_shaderset(shaderset);
    if (bytes != nullptr) out = *bytes;
    return bytes != nullptr;
}

std::optional<EditorController::PropMaterial> EditorController::prop_material(ActorId id) const {
    if (!session_.is_open()) return std::nullopt;
    const model::Actor* actor = model::find_actor(document(), id);
    const std::optional<u64> model = actor ? importers::static_model_of(*actor) : std::nullopt;
    if (!model) return std::nullopt;
    std::vector<u8> bytes;
    if (!importers::document_static_instances(document(), bytes)) return std::nullopt;
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes);
    if (!table.has_value()) return std::nullopt;
    const auto& t = table.value();
    const auto asset = std::find_if(t.assets.begin(), t.assets.end(), [&](const auto& a) { return a.model == *model; });
    if (asset == t.assets.end() || u64{asset->first_shaderset} + asset->shaderset_row_count > t.shadersets.size()) return std::nullopt;
    PropMaterial out;
    out.model = *model;
    for (u32 i = 0; i < asset->shaderset_row_count; ++i) {
        const codecs::KeyValue64& r = t.shadersets[asset->first_shaderset + i];
        out.rows.push_back({r.key, r.value});
    }
    for (const model::Actor& a : document().actors) out.props_sharing += importers::static_model_of(a) == model ? 1 : 0;
    return out;
}

namespace {

using ColourParts = Result<std::vector<persist::AuthoredCommand>>;

ColourParts colour_refusal(const char* code, std::string message) {
    return ColourParts(std::vector<Diagnostic>{{Severity::Blocking, code, std::move(message), {}, {}}});
}

ColourParts colour_failure(const Status& failed) {
    return ColourParts(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

template <class T>
ColourParts colour_failure(const Result<T>& failed) {
    return ColourParts(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

constexpr std::string_view kColourLabel = "Change colour";

// The linear colour each selected tube or goal should show, written in its variable's own space. The row's w
// and the team index are never touched.
ColourParts author_script_colour(const model::Document& doc, std::span<const ActorId> ids, const bakes::ColourSource& source,
                                 const std::array<f32, 3>& linear) {
    std::vector<bakes::ScriptVarRef> targets;
    std::vector<std::array<f32, 4>> stored;
    for (ActorId id : ids) {
        const model::Actor* actor = model::find_actor(doc, id);
        const std::optional<bakes::ScriptColourSite> site = actor ? bakes::script_colour_site(doc, *actor) : std::nullopt;
        if (!site || std::find(targets.begin(), targets.end(), site->var) != targets.end()) continue;
        targets.push_back(site->var);
        stored.push_back(site->stored);
    }
    if (targets.empty() && source.script_var) targets.push_back(*source.script_var);
    if (targets.empty()) return colour_refusal("MAT.COLOUR.NO_SCRIPT", "No team script colours the selection, so nothing was changed.");

    std::vector<persist::AuthoredCommand> parts;
    for (std::size_t t = 0; t < targets.size(); ++t) {
        const bakes::ScriptVarRef& var = targets[t];
        const std::optional<std::array<f32, 3>> rgb = bakes::script_stored_of_linear(var.space, linear);
        if (!rgb)
            return colour_refusal("MAT.COLOUR.ABOVE_ONE", "This script reads its colour as sRGB, which cannot hold a channel above 1, so nothing was changed.");
        // The colour it already shows: no override row is added and the stored value keeps its bits.
        if (t < stored.size() && bakes::script_colour_unchanged(stored[t], *rgb) && !perf::mutant("script_colour_rewrite_same")) continue;
        const std::array<f32, 4> value{(*rgb)[0], (*rgb)[1], (*rgb)[2], t < stored.size() ? stored[t][3] : 1.f};
        const model::Actor* actor = model::find_actor(doc, var.actor);
        const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
        const model::ComponentInstance* row = nullptr;
        if (actor != nullptr)
            for (const model::ComponentInstance& c : actor->components)
                if (c.system == script && c.instance_name == var.component) row = &c;
        if (row == nullptr) return colour_refusal("MAT.COLOUR.NO_SCRIPT", "The team script is no longer in the level, so nothing was changed.");
        model::ComponentInstance after = *row;
        if (Status written = bakes::set_script_colour_override(after, var, value); !written.ok())
            return colour_failure(written);
        if (after.fields.size() != row->fields.size()) {
            Result<persist::AuthoredCommand> replaced = persist::author_replace_component(doc, actor->id, std::move(after), std::string(kColourLabel));
            if (!replaced.ok()) return colour_failure(replaced);
            parts.push_back(std::move(replaced.value()));
            continue;
        }
        // The override row existed: only its four channels changed, in place.
        for (std::size_t i = 0; i < after.fields.size(); ++i) {
            const auto& [field, next] = after.fields[i];
            const model::FieldValue& previous = row->fields[i].second;
            if (same_scalar(previous, next)) continue;
            Result<persist::AuthoredCommand> set = persist::author_set_field(actor->id, actor->nodeid, row->system, row->instance_name, field,
                                                                             next, previous, std::string(kColourLabel));
            if (!set.ok()) return colour_failure(set);
            parts.push_back(std::move(set.value()));
        }
    }
    return ColourParts(std::move(parts));
}

// Each selected prop's own tint, on every row the preview and the baker read; a prop its team script colours
// is skipped, because the script replaces that tint in game.
ColourParts author_instance_colour(const model::Document& doc, std::span<const ActorId> ids, const std::array<f32, 3>& srgb) {
    static constexpr std::string_view kChannel[4] = {"r", "g", "b", "a"};
    const std::array<f32, 4> next{srgb[0], srgb[1], srgb[2], 1.f};
    std::vector<persist::AuthoredCommand> parts;
    std::size_t tinted = 0;
    for (ActorId id : ids) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr || bakes::script_colour_site(doc, *actor)) continue;
        const std::vector<const model::ComponentInstance*> rows = bakes::colour_rows(*actor);
        tinted += rows.empty() ? 0 : 1;
        for (const model::ComponentInstance* row : rows) {
            for (int k = 0; k < 4; ++k) {
                const std::optional<FieldId> field = codecs::record_field_id(row->system, kChannel[k]);
                if (!field) return colour_refusal("MAT.COLOUR.NO_TINT", "This prop's placement row has no colour fields, so nothing was changed.");
                const model::FieldValue* stored = nullptr;
                for (const auto& [f, v] : row->fields)
                    if (f == *field) stored = &v;
                // An absent channel reads as white, so undo writes white back.
                const model::FieldValue previous = stored != nullptr ? *stored : model::FieldValue{registry::ValueKind::F32, 1.f};
                const model::FieldValue value{registry::ValueKind::F32, next[k]};
                if (same_scalar(previous, value)) continue;
                Result<persist::AuthoredCommand> set = persist::author_set_field(actor->id, actor->nodeid, row->system, row->instance_name,
                                                                                 *field, value, previous,
                                                                                 std::string(kColourLabel));
                if (!set.ok()) return colour_failure(set);
                parts.push_back(std::move(set.value()));
            }
        }
    }
    if (tinted == 0)
        return colour_refusal("MAT.COLOUR.SCRIPT_DRIVEN", "These props take their colour from their team script; change the team colour instead.");
    return ColourParts(std::move(parts));
}

u32 rgba8_of(const std::array<f32, 3>& srgb, u32 alpha_from) {
    u32 out = alpha_from & 0xFF000000u;
    for (int k = 0; k < 3; ++k) out |= static_cast<u32>(std::lround(std::clamp(srgb[k], 0.f, 1.f) * 255.f)) << (8 * k);
    return out;
}

u32 rgba8_times(u32 rgba, const std::array<f32, 3>& srgb) {
    u32 out = rgba & 0xFF000000u;
    for (int k = 0; k < 3; ++k) {
        const f32 channel = static_cast<f32>((rgba >> (8 * k)) & 0xFFu) * std::clamp(srgb[k], 0.f, 1.f);
        out |= static_cast<u32>(std::lround(channel)) << (8 * k);
    }
    return out;
}

// The model whose built-in colours a prop shows: its static placement's, else its instanced-model row's, as
// bakes::colour_sources lists them.
std::optional<u64> colour_model_of(const model::Actor& actor) {
    if (const std::optional<u64> placed = importers::static_model_of(actor)) return placed;
    for (const model::ComponentInstance* row : bakes::colour_rows(actor)) {
        const Result<model::FieldRef> ref = model::FieldAccess::resolve(row->system, "asset");
        const model::FieldValue* value = ref.ok() ? model::FieldAccess::read(*row, ref.value()) : nullptr;
        if (value == nullptr) continue;
        const Symbol64* symbol = std::get_if<Symbol64>(&value->v);
        const u64* number = std::get_if<u64>(&value->v);
        const u64 asset = symbol != nullptr ? static_cast<u64>(*symbol) : number != nullptr ? *number : 0;
        if (asset != 0 && asset != ~0ull) return asset;
    }
    return std::nullopt;
}

// A built-in COLOR0 value of an imported model: that value everywhere in the mesh, or every value multiplied
// for "Tint all". A stock model's colours need a derived model (the splitter), which is not built yet.
ColourParts author_mesh_colour(const model::Document& doc, std::span<const ActorId> ids, const bakes::ColourSource& source,
                               const std::array<f32, 3>& srgb) {
    std::vector<persist::ResourceChange> changes;
    for (ActorId id : ids) {
        const model::Actor* actor = model::find_actor(doc, id);
        const std::optional<u64> model_key = actor ? colour_model_of(*actor) : std::nullopt;
        if (!model_key) continue;
        const auto mesh = std::find_if(doc.resources.begin(), doc.resources.end(), [&](const model::Resource& r) {
            return r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == *model_key && std::holds_alternative<model::MeshBody>(r.body);
        });
        if (mesh == doc.resources.end())
            return colour_refusal("MAT.COLOUR.STOCK_MESH",
                                  "This model's built-in colours are part of the stock model; changing them needs the model splitter, which is not built yet.");
        if (std::any_of(changes.begin(), changes.end(), [&](const persist::ResourceChange& c) { return c.id == mesh->id; })) continue;
        model::MeshBody body = std::get<model::MeshBody>(mesh->body);
        bool changed = false;
        for (u32& c : body.colors_rgba8) {
            const u32 next = !source.colour0 ? rgba8_times(c, srgb) : c == *source.colour0 ? rgba8_of(srgb, c) : c;
            changed |= next != c;
            c = next;
        }
        if (changed) changes.push_back({mesh->id, model::ModelFragment{std::move(body)}});
    }
    if (changes.empty()) return ColourParts(std::vector<persist::AuthoredCommand>{});
    Result<persist::AuthoredCommand> set = persist::author_resource_set(doc, changes, std::string(kColourLabel));
    if (!set.ok()) return colour_failure(set);
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(set.value()));
    return ColourParts(std::move(parts));
}

}  // namespace

Status EditorController::set_colour_source(std::span<const ActorId> ids, const bakes::ColourSource& source,
                                           std::array<f32, 4> srgb_or_linear) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    // `source` can name the script of a launch tube that outlives the object it was read from.
    if (std::ranges::none_of(ids, [this](ActorId id) { return model::find_actor(document(), id) != nullptr; }))
        return refuse("UI.EDIT.NO_ACTOR", "The object to colour is no longer in the level.");
    const bool given_linear = srgb_or_linear[3] < 0.f;
    for (int k = 0; k < 3; ++k)
        if (!(srgb_or_linear[k] >= 0.f) || !std::isfinite(srgb_or_linear[k]))
            return blocked("MAT.COLOUR.RANGE", "A colour channel must be a number that is not negative, so nothing was changed.");
    // A script colour is stored linear: a linear value goes in as it is, a picker's sRGB through the one display curve.
    std::array<f32, 3> linear{srgb_or_linear[0], srgb_or_linear[1], srgb_or_linear[2]};
    if (!given_linear) linear = bakes::script_colour_of_pick(linear);
    // A prop's tint and a vertex colour are stored as the value the game raises to 2.2.
    std::array<f32, 3> srgb{};
    for (int k = 0; k < 3; ++k) srgb[k] = given_linear ? std::pow(srgb_or_linear[k], 1.f / 2.2f) : srgb_or_linear[k];
    ColourParts parts = colour_refusal("MAT.COLOUR.ELSEWHERE", "");
    bool tinted_instead = false;
    switch (source.kind) {
        case bakes::ColourSourceKind::ScriptTeam:     parts = author_script_colour(document(), ids, source, linear); break;
        case bakes::ColourSourceKind::InstanceColour: parts = author_instance_colour(document(), ids, srgb); break;
        case bakes::ColourSourceKind::VertexColour:
            parts = author_mesh_colour(document(), ids, source, srgb);
            // "Tint all" on a stock model multiplies every built-in colour, as the prop's own colour does; one
            // built-in value alone still needs the model splitter.
            if (!source.colour0 && !parts.ok() && !perf::mutant("stock_mesh_tint_refuse")
                && std::ranges::any_of(parts.diagnostics(), [](const Diagnostic& d) { return d.code == "MAT.COLOUR.STOCK_MESH"; })) {
                parts = author_instance_colour(document(), ids, srgb);
                tinted_instead = true;
            }
            break;
        case bakes::ColourSourceKind::MaterialTint:
        case bakes::ColourSourceKind::MaterialGlow:
        case bakes::ColourSourceKind::Texture:
            return blocked("MAT.COLOUR.USE_MATERIAL", "A material's colour is changed under Look, where the change reaches every prop that shares it.");
        case bakes::ColourSourceKind::Look:
            return blocked("MAT.COLOUR.LOOK", "The map's look tints the whole screen; it is not this prop's colour.");
    }
    if (!parts.ok()) return apply_authored(Result<persist::AuthoredCommand>(std::vector<Diagnostic>(
                                               parts.diagnostics().begin(), parts.diagnostics().end())), "colour edit");
    if (parts.value().empty()) return {};
    Status applied = apply_grouped(persist::author_compound(std::move(parts.value()), std::string(kColourLabel)), material_edit_key_,
                                   std::string(kColourLabel), "colour edit");
    if (applied.ok() && tinted_instead) {
        applied.add({Severity::Info, "MAT.COLOUR.STOCK_MESH",
                     "The stock model's built-in colours cannot change, so the prop's own colour tints them all instead.", {}, {}});
    }
    return applied;
}

Status EditorController::set_prop_material(ActorId id, importers::ShadersetRow row) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::optional<PropMaterial> current = prop_material(id);
    if (!current) return refuse("UI.MATERIAL.NOT_A_PROP", "The selection is not a static prop, so it has no material to change.");
    // An imported model's own materials bind its textures over the row's (bit 9), so the row alone
    // would keep the import's look in game. Its materials take the row's stock values instead, and
    // every imported model drawing one of them takes the row with it.
    std::set<u64> models{current->model};
    std::set<ResourceId> materials;
    for (bool grew = true; grew;) {
        grew = false;
        for (const model::Resource& r : document().resources) {
            const auto* mesh = r.kind == model::ResourceKind::Mesh ? std::get_if<model::MeshBody>(&r.body) : nullptr;
            if (mesh == nullptr) continue;
            const bool drawn = models.contains(static_cast<u64>(r.name));
            const bool shares = std::ranges::any_of(mesh->submeshes, [&](const model::MeshSubmesh& s) { return materials.contains(s.material); });
            if (!drawn && !shares) continue;
            grew |= models.insert(static_cast<u64>(r.name)).second;
            for (const model::MeshSubmesh& s : mesh->submeshes) {
                const model::Resource* m = model::find_resource(document(), s.material);
                if (m != nullptr && m->kind == model::ResourceKind::Material) grew |= materials.insert(s.material).second;
            }
        }
    }
    const codecs::MaterialFamily* family = codecs::material_family(row.shaderset, static_cast<u32>(row.element));
    if (!materials.empty() && family == nullptr) {
        return refuse("UI.MATERIAL.NO_FAMILY",
                      "No stock prop draws with this material, so an imported model cannot take it. Pick another material.");
    }
    std::vector<ResourceId> worn;
    for (const ResourceId material : materials) {
        const model::Resource* m = model::find_resource(document(), material);
        const auto* body = m ? std::get_if<model::MaterialBody>(&m->body) : nullptr;
        if (body == nullptr || family == nullptr) continue;
        model::MaterialBody next = codecs::wear_stock_family(*body, *family);
        const bool same_colour = next.bakecolor.x == body->bakecolor.x && next.bakecolor.y == body->bakecolor.y &&
                                 next.bakecolor.z == body->bakecolor.z && next.bakecolor.w == body->bakecolor.w;
        if (!body->bindings.empty() || !body->stock_textures.empty() || !body->scalar_params.empty() || !same_colour) {
            worn.push_back(material);
        }
    }

    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::string label = "Change material";
    const std::size_t depth = session_.commands().undo_depth();
    Status status;
    const auto step = [&](Result<persist::AuthoredCommand> authored) {
        if (authored.has_value()) {
            authored.value().command = std::make_unique<GroupedStep>(std::move(authored.value().command), key, label);
        }
        const Status one = apply_authored(std::move(authored), "material change");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        return one.ok();
    };
    bool ok = true;
    for (const u64 model : models) {
        Result<std::optional<model::BodyPatch>> patch = importers::retarget_model_shadersets(document(), model, row);
        if (!patch.has_value()) {
            // A part whose props were all deleted keeps its mesh for undo but has no table row.
            const bool unplaced = model != current->model && std::ranges::any_of(patch.diagnostics(), [](const Diagnostic& d) { return d.code == "CB.SI.NO_MODEL"; });
            if (unplaced) continue;
            for (const Diagnostic& d : patch.diagnostics()) status.add(d);
            ok = false;
            break;
        }
        if (!patch.value()) continue;
        const model::BodyPatch& p = *patch.value();
        const model::Resource* table = nullptr;
        for (const model::Resource& r : document().resources) {
            if (r.kind == p.kind && r.name == p.name) table = &r;
        }
        if (table == nullptr) {
            status.add({Severity::Blocking, "UI.MATERIAL.NO_TABLE", "This level has no static-instance table.", {}, {}});
            ok = false;
            break;
        }
        ok = step(persist::author_set_resource_body(table->id, table->name, p.after, p.before, label));
        if (!ok) break;
    }
    // ER-15: a converted material still under the game's key takes the map's own copy before it wears the row.
    if (ok && !worn.empty()) {
        const Status wore = mated::with_material_key(*this, key, [&]() -> Status {
            Status out;
            for (const ResourceId material : worn) {
                const Result<EditableMaterial> own = take_editable(*this, material, label);
                if (!own.has_value()) return Status(std::vector<Diagnostic>(own.diagnostics().begin(), own.diagnostics().end()));
                const model::Resource* m = model::find_resource(document(), own.value().id());
                const auto* body = m ? std::get_if<model::MaterialBody>(&m->body) : nullptr;
                if (body == nullptr) {
                    return refuse("UI.MATERIAL.COPY_MISSING", "A material this model draws is missing after its copy, so the material did not change.");
                }
                const Status written = write_material_body(*this, own.value(), codecs::wear_stock_family(*body, *family), label);
                for (const Diagnostic& d : written.diagnostics()) out.add(d);
                if (!written.ok()) return out;
                for (const Diagnostic& d : own.value().notice().diagnostics()) out.add(d);
            }
            return out;
        });
        for (const Diagnostic& d : wore.diagnostics()) status.add(d);
        ok = wore.ok();
    }
    if (!ok && session_.commands().undo_depth() != depth) undo();
    return status;
}

namespace {

// The resource names an import takes: "model/<name>[/partN]", ".../mat/<name>". Textures take importers::texture_resource_key.
Result<ResourceNameHash> import_name(std::string_view level, const std::string& local) {
    Result<keys::MapScopedKey> key = keys::map_scoped(level, local);
    if (!key.has_value()) return Result<ResourceNameHash>(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
    return Result<ResourceNameHash>(static_cast<ResourceNameHash>(static_cast<u64>(key.value().hash)));
}

}  // namespace

namespace {

Aabb positions_bounds(const model::MeshBody& mesh) {
    Aabb box{mesh.positions.front(), mesh.positions.front()};
    for (const Vec3& p : mesh.positions) {
        box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
        box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
    }
    return box;
}

// Stock lodtiers ends over the near mesh's bounding radius, the medians of the game's 685 multi-tier models: tier k
// ends at kLodBoundaries[k] radii, and the last tier present ends at kLodLastFar radii.
constexpr std::array<f32, 4> kLodBoundaries{3.92f, 6.87f, 17.93f, 259.40f};
constexpr f32                kLodLastFar = 810.71f;

// The radius mesh_encoder writes: about the box centre, out to the farthest point.
f32 bounding_radius(std::span<const Vec3> points) {
    if (points.empty()) return 0.f;
    Vec3 lo = points.front(), hi = points.front();
    for (const Vec3& p : points) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const Vec3 c{0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z)};
    f32 far2 = 0.f;
    for (const Vec3& p : points) far2 = std::max(far2, (p.x - c.x) * (p.x - c.x) + (p.y - c.y) * (p.y - c.y) + (p.z - c.z) * (p.z - c.z));
    return std::sqrt(far2);
}

// The file's object a part came from, without its _LOD<n> ending; empty when the import kept no objects.
std::string object_name_of(const EditorController::ImportedLayout& layout, std::size_t part) {
    if (part >= layout.part_names.size()) return {};
    const std::optional<importers::LodNodeName> lod = importers::lod_node_name(layout.part_names[part]);
    return lod ? lod->base : layout.part_names[part];
}

// Keep levels of detail: each part of an object that has levels, past its first tier-0 part, to that near part, with at
// most four levels past the near one, the most the game's five lodtiers rows hold. A tier-0 part past the first is
// another row of the near level: the import splits a level over kMaxPartVertices into parts, and stock holds such a
// level as one lodtiers row over several mesh rows (row_span 2 to 10 on 479 stock tiers, FWR-65). near_of stays -1 for
// a part placed as an object.
Status match_lod_parts(const EditorController::ImportedLayout& layout, std::size_t parts, std::vector<int>& near_of) {
    const auto tier_of = [&](std::size_t i) { return i < layout.part_lod_tier.size() ? layout.part_lod_tier[i] : 0u; };
    std::unordered_map<std::string, int> near_by_object;
    std::unordered_map<std::string, std::vector<u32>> levels_of;   // an object's tiers past 0
    for (std::size_t i = 0; i < parts; ++i) {
        if (tier_of(i) == 0) near_by_object.emplace(object_name_of(layout, i), static_cast<int>(i));
        else levels_of[object_name_of(layout, i)];
    }
    Status status;
    for (std::size_t i = 0; i < parts && status.ok(); ++i) {
        const std::string object = object_name_of(layout, i);
        const auto levels = levels_of.find(object);
        if (levels == levels_of.end()) continue;
        const auto near = near_by_object.find(object);
        if (near == near_by_object.end()) {
            status.add({Severity::Blocking, "UI.IMPORT.LOD_NO_NEAR", "A level of detail of \"" + object + "\" has no _LOD0 object in the file to belong to.", {}, {}});
            continue;
        }
        if (near->second == static_cast<int>(i)) continue;
        if (tier_of(i) > 0 && std::ranges::find(levels->second, tier_of(i)) == levels->second.end()) levels->second.push_back(tier_of(i));
        if (levels->second.size() > kLodBoundaries.size()) {
            status.add({Severity::Blocking, "UI.IMPORT.LOD_TOO_MANY", "\"" + object + "\" has more than 5 levels of detail; the game draws at most 5.", {}, {}});
        } else {
            near_of[i] = near->second;
        }
    }
    return status;
}

// A near mesh's bands at the stock distances for `radius`, one per row past its own, in row order: tiers[k] is row k's
// level, 0 for another row of the near level. The 0s lead and the rest ascend; the rows of one level share its distances.
std::vector<model::MeshLodBand> lod_bands_for(std::span<const u32> tiers, std::span<const ResourceId> meshes, f32 radius) {
    std::vector<u32> levels;
    for (const u32 t : tiers) {
        if (t > 0 && (levels.empty() || levels.back() != t)) levels.push_back(t);
    }
    std::vector<model::MeshLodBand> bands;
    std::size_t j = 0;
    for (std::size_t k = 0; k < tiers.size(); ++k) {
        if (tiers[k] == 0) {
            bands.push_back({meshes[k], 0.f, radius * kLodBoundaries[0]});
            continue;
        }
        while (levels[j] != tiers[k]) ++j;
        const f32 to = j + 1 == levels.size() ? kLodLastFar : kLodBoundaries[j + 1];
        bands.push_back({meshes[k], radius * kLodBoundaries[j], radius * to});
    }
    return bands;
}

// Each near part's bands, at the stock distances for the radius of its whole near level. The band meshes are named in
// lod_refs and resolved to resource ids when AddImportResources creates them. The parts' material ids are not made yet
// either, so a band follows the near level's materials by the file's material index of each submesh.
void attach_lod_bands(std::vector<model::MeshBody>& parts, std::span<const int> near_of, const EditorController::ImportedLayout& layout,
                      std::span<const ResourceNameHash> names, std::span<const std::vector<int>> submesh_materials,
                      std::vector<std::vector<u64>>& lod_refs) {
    const auto materials_of = [&](std::size_t p) {
        return p < submesh_materials.size() ? std::span<const int>(submesh_materials[p]) : std::span<const int>{};
    };
    std::vector<std::vector<std::size_t>> bands_of(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (near_of[i] >= 0) bands_of[static_cast<std::size_t>(near_of[i])].push_back(i);
    }
    for (std::size_t near = 0; near < parts.size(); ++near) {
        std::vector<std::size_t>& bands = bands_of[near];
        if (bands.empty()) continue;
        std::ranges::stable_sort(bands, {}, [&](std::size_t i) { return layout.part_lod_tier[i]; });
        std::vector<u32> tiers;
        std::vector<const model::MeshBody*> near_rows;
        std::vector<Vec3> near_points = parts[near].positions;
        for (const std::size_t i : bands) {
            tiers.push_back(layout.part_lod_tier[i]);
            lod_refs[near].push_back(static_cast<u64>(names[i]));
            if (layout.part_lod_tier[i] != 0) continue;
            near_rows.push_back(&parts[i]);
            near_points.insert(near_points.end(), parts[i].positions.begin(), parts[i].positions.end());
        }
        parts[near].lod_tiers = lod_bands_for(tiers, std::vector<ResourceId>(bands.size()), bounding_radius(near_points));
        for (std::size_t k = 0; k < bands.size() && k < parts[near].lod_tiers.size(); ++k) {
            parts[near].lod_tiers[k].near_submesh = codecs::lod_band_material_follows(materials_of(near), materials_of(bands[k]));
        }
        const u64 near_hash = codecs::lod_near_hash(parts[near], near_rows);
        for (model::MeshLodBand& band : parts[near].lod_tiers) band.near_hash = near_hash;
    }
}

// The objects an import places, in order: a movable import's root first, then one per part. A null part is left out
// and the rest keep their numbers. `parts`, `bounds` and `placement.parts` run in `meshes` order.
Result<std::vector<persist::ActorTemplate>> import_templates(std::string_view name, std::span<const u64> meshes,
                                                             std::span<const model::MeshBody* const> parts,
                                                             std::span<const Aabb> bounds, const PlacementTemplate& placement,
                                                             std::span<const std::string> object_names = {}) {
    using Out = std::vector<persist::ActorTemplate>;
    Out out;
    std::unordered_map<std::string, u32> named;   // a file object split into several parts: Name, Name_2, ...
    if (placement.movable) {
        Result<std::vector<model::ComponentInstance>> root = importers::mesh::movable_root_components();
        if (!root.has_value()) return Result<Out>(diagnostics_of(root));
        persist::ActorTemplate tmpl;
        tmpl.name = std::string(name);
        tmpl.components = std::move(root.value());
        out.push_back(std::move(tmpl));
    }
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        if (parts[i] == nullptr) continue;
        const auto mesh = static_cast<ResourceNameHash>(meshes[i]);
        Result<std::vector<model::ComponentInstance>> components =
            placement.movable ? importers::mesh::movable_mesh_components(mesh) : importers::mesh::static_mesh_components(mesh, bounds[i]);
        if (!components.has_value()) return Result<Out>(diagnostics_of(components));
        for (model::ComponentInstance& comp : components.value()) {
            if (comp.system == codecs::static_instance_system()) codecs::set_imported_collision(comp, placement.parts[i].collision);
        }
        persist::ActorTemplate tmpl;
        if (i < object_names.size() && !object_names[i].empty()) {
            const u32 seen = ++named[object_names[i]];
            tmpl.name = seen == 1 ? object_names[i] : object_names[i] + "_" + std::to_string(seen);
        } else {
            tmpl.name = meshes.size() == 1 && !placement.movable ? std::string(name) : std::string(name) + "_part_" + std::to_string(i + 1);
        }
        tmpl.components = std::move(components.value());
        tmpl.closure = importers::document_mesh_closure(meshes[i], static_cast<u32>(parts[i]->submeshes.size()),
                                                        static_cast<u32>(parts[i]->positions.size()), placement.parts[i].row);
        out.push_back(std::move(tmpl));
    }
    return Result<Out>(std::move(out));
}

// Separate objects keeps the file's tree (design 3.8 Edge cases): a mesh-less object above placed geometry becomes an
// empty parent, a part goes under its object's parent (a split object's later parts beside its first), and several
// top-level objects go under one parent named after the import. Without objects a movable import's parts go under its
// root, as before. Empties and that parent are added to `templates`; per template, the template it goes under
// (-1: the top) and whether it draws a part.
struct ImportTree {
    std::vector<int>  parent;
    std::vector<bool> draws;
};
Result<ImportTree> import_tree(std::string_view name, const EditorController::ImportedLayout& layout,
                               std::span<const model::MeshBody* const> parts, bool movable,
                               std::vector<persist::ActorTemplate>& templates) {
    const auto at = [](int i) { return static_cast<std::size_t>(i); };
    ImportTree tree;
    tree.parent.assign(templates.size(), movable ? 0 : -1);
    tree.draws.assign(templates.size(), true);
    if (movable) {
        tree.parent[0] = -1;
        tree.draws[0] = false;
    }
    const std::vector<importers::ImportedObject>& objects = layout.objects;
    if (objects.empty()) return Result<ImportTree>(std::move(tree));
    const auto valid = [&](int o) { return o >= 0 && at(o) < objects.size() ? o : -1; };
    std::vector<int> part_template(parts.size(), -1);
    int next = movable ? 1 : 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (parts[i] != nullptr) part_template[i] = next++;
    }
    const auto object_of = [&](std::size_t part) { return part < layout.part_object.size() ? valid(layout.part_object[part]) : -1; };
    std::vector<int>  object_template(objects.size(), -1);
    std::vector<bool> needed(objects.size(), false);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const int o = object_of(i);
        if (part_template[i] < 0 || o < 0) continue;
        if (object_template[at(o)] < 0) object_template[at(o)] = part_template[i];
        for (int a = o; a >= 0 && !needed[at(a)]; a = valid(objects[at(a)].parent)) needed[at(a)] = true;
    }
    for (std::size_t o = 0; o < objects.size(); ++o) {
        if (!needed[o] || object_template[o] >= 0) continue;
        persist::ActorTemplate empty;
        empty.name = objects[o].name;
        if (movable) {   // an empty under a movable root moves with it
            Result<std::vector<model::ComponentInstance>> row = importers::mesh::movable_root_components();
            if (!row.has_value()) return Result<ImportTree>(diagnostics_of(row));
            empty.components = std::move(row.value());
        }
        object_template[o] = static_cast<int>(templates.size());
        templates.push_back(std::move(empty));
        tree.parent.push_back(-1);
        tree.draws.push_back(false);
    }
    const auto above = [&](int o) {
        const int p = valid(objects[at(o)].parent);
        return p >= 0 ? object_template[at(p)] : -1;
    };
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const int o = object_of(i);
        if (part_template[i] >= 0 && o >= 0) tree.parent[at(part_template[i])] = above(o);
    }
    for (std::size_t o = 0; o < objects.size(); ++o) {
        if (needed[o] && !tree.draws[at(object_template[o])]) tree.parent[at(object_template[o])] = above(static_cast<int>(o));
    }
    if (movable) {
        for (std::size_t t = 1; t < tree.parent.size(); ++t) {
            if (tree.parent[t] < 0) tree.parent[t] = 0;
        }
        return Result<ImportTree>(std::move(tree));
    }
    if (std::ranges::count(tree.parent, -1) < 2) return Result<ImportTree>(std::move(tree));
    persist::ActorTemplate root;
    root.name = std::string(name);
    templates.insert(templates.begin(), std::move(root));
    for (int& p : tree.parent) p = p < 0 ? 0 : p + 1;
    tree.parent.insert(tree.parent.begin(), -1);
    tree.draws.insert(tree.draws.begin(), false);
    return Result<ImportTree>(std::move(tree));
}

// A template read off the copies a project holds, for an import recorded before templates were kept. The import gave
// every part Block All on the first stock surface, so the template keeps that, not a copy's later edit. nullopt when
// some part has no copy. The lights are those attached to the first part's copy (a movable's root).
std::optional<PlacementTemplate> placement_from_copies(const model::Document& doc, std::span<const u64> meshes,
                                                       std::span<const importers::ShadersetRowUser> users) {
    std::unordered_map<u64, const model::Actor*> drawn_by;
    for (const model::Actor& a : doc.actors) {
        if (const u64 mesh = actor_model_asset(a); mesh != 0) drawn_by.try_emplace(mesh, &a);
    }
    PlacementTemplate placement;
    const model::Actor* lead = nullptr;
    for (const u64 mesh : meshes) {
        const auto drawn = drawn_by.find(mesh);
        if (drawn == drawn_by.end()) return std::nullopt;
        if (lead == nullptr) lead = drawn->second;
        PlacementPart part{{codecs::CollisionPreset::BlockAll, codecs::stock_surface_types().front().symbol}, std::nullopt};
        if (const auto user = std::ranges::find(users, mesh, &importers::ShadersetRowUser::model); user != users.end()) part.row = user->row;
        placement.parts.push_back(part);
    }
    if (lead == nullptr) return std::nullopt;
    const model::Actor* first = lead;
    if (lead->parent && !importers::static_model_of(*lead)) {
        const model::Actor* parent = model::find_actor(doc, *lead->parent);
        if (parent != nullptr && actor_model_asset(*parent) == 0) {
            placement.movable = true;
            first = parent;
        }
    }
    for (const model::SceneLight& light : doc.lights) {
        if (light.attached_to && *light.attached_to == first->id) placement.lights.push_back({light.name, model::read_fields(light), light.pose});
    }
    return placement;
}

}  // namespace

void EditorController::capture_import_placements() {
    if (!session_.is_open() || std::ranges::all_of(import_sources_, [](const ImportSource& s) { return s.placement.has_value(); })) return;
    std::vector<importers::ShadersetRowUser> users;
    if (Result<std::vector<importers::ShadersetRowUser>> listed = importers::level_shaderset_row_users(document()); listed.has_value()) {
        users = std::move(listed.value());
    }
    for (ImportSource& s : import_sources_) {
        if (!s.placement) s.placement = placement_from_copies(document(), s.meshes, users);
    }
}

// A Blender round trip of a mesh export: each slot named after a game material draws that material again, with
// the game's own shader row on a static import (swap_prop_material), instead of the file's converted copy.
Status EditorController::relink_game_materials(std::span<const ActorId> placed, const std::unordered_map<u64, u64>& game_of) {
    Status notes;
    if (game_of.empty()) return notes;
    std::unordered_map<u64, ResourceId> recreated;   // a ledger key -> the copy made for it this import
    for (ActorId id : placed) {
        const std::vector<PropMaterialSlot> slots = prop_material_slots(id);
        for (u32 slot = 0; slot < slots.size(); ++slot) {
            const auto game = game_of.find(slots[slot].material);
            if (game == game_of.end()) continue;
            // A custom material this project made and no longer holds: a copy of its base under its label (MATERIALS §5.8).
            const LedgerEntry* entry = find_ledger_entry(material_ledger_, game->second);
            if (entry != nullptr && resource_named(document(), model::ResourceKind::Material, game->second) == nullptr
                && resource_named(document(), model::ResourceKind::MaterialEdit, game->second) == nullptr) {
                auto copy = recreated.find(entry->key);
                if (copy == recreated.end()) {
                    const Result<ResourceId> made = create_material(*this, {{.stock = entry->base}, entry->label});
                    if (!made.has_value()) continue;
                    copy = recreated.emplace(entry->key, made.value()).first;
                    notes.add({Severity::Info, "UI.IMPORT.LEDGER",
                               "'" + entry->label + "' was a custom material of this project; it is made again from its game material, but its edits were deleted from this project.",
                               {}, {}});
                }
                const AssignTarget target{.prop = id, .slot = slot};
                if (assign_material(*this, std::span(&target, 1), copy->second, codecs::EditScope::Everywhere).ok()) continue;
            }
            const Status swapped = swap_prop_material(std::span(&id, 1), slot, game->second, codecs::EditScope::Everywhere);
            if (swapped.ok()) continue;
            std::string why;
            for (const Diagnostic& d : swapped.diagnostics()) why += " " + d.message;
            notes.add({Severity::Warning, "UI.IMPORT.RELINK",
                       "A slot named after game material " + shown_symbol(game->second, &document()) + " keeps the file's material:" + why, {}, {}});
        }
    }
    return notes;
}

namespace {

// A small picture of one linear colour, for a row that shows a base colour only through its map.
Result<importers::ImportedTexture> plain_colour_texture(const Vec4& colour) {
    constexpr u32 kSize = 16;
    const std::array<f32, 3> rgb{std::clamp(colour.x, 0.f, 1.f), std::clamp(colour.y, 0.f, 1.f), std::clamp(colour.z, 0.f, 1.f)};
    std::vector<f32> pixels;
    pixels.reserve(std::size_t{kSize} * kSize * 4);
    for (u32 i = 0; i < kSize * kSize; ++i) pixels.insert(pixels.end(), {rgb[0], rgb[1], rgb[2], 1.f});
    importers::PixelImportRequest request;
    request.width = request.height = kSize;
    request.rgba = pixels;
    request.linear = true;
    request.dxgi_format = importers::target_texture_format(codecs::Platform::Win10, codecs::InputRole::Albedo, 0);
    request.bc7_quality = codecs::BcQuality::Quick;
    Result<importers::TextureImportResult> made = importers::import_texture_pixels(request);
    if (!made.has_value()) return Result<importers::ImportedTexture>(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
    char name[64];
    std::snprintf(name, sizeof name, "plain %08x %08x %08x", std::bit_cast<u32>(rgb[0]), std::bit_cast<u32>(rgb[1]), std::bit_cast<u32>(rgb[2]));
    return importers::ImportedTexture{"plain/basecolor", static_cast<u64>(rad_hash(name)), std::move(made.value().body)};
}

}  // namespace

Status EditorController::build_import_materials(std::string_view name, const std::string& base, ImportedMaterials& materials,
                                                std::span<const model::MeshBody> parts, ImportMaterialSet& out,
                                                std::span<const std::optional<importers::ShadersetRow>> keep_family) {
    const std::string& level = session_.settings().level_name;
    const ShadersetBytes fetch = [this](u64 s, std::vector<u8>& out) { return shaderset_bytes(s, out); };
    Result<std::vector<StockMaterial>> families = stock_materials(document(), fetch, stock_file_reader());
    std::optional<std::vector<StockMaterial>> catalog_blend, catalog_mask;   // computed on first need, once per import
    const std::string texture_stem = detail::import_shares_texture_resource() ? "model/" + std::string(name) : base;
    out.family_of.assign(materials.materials.size(), std::nullopt);
    out.material_names.assign(materials.materials.size(), 0);
    std::vector<std::optional<importers::ShadersetRow>>& family_of = out.family_of;
    std::vector<u64>& material_names = out.material_names;
    std::vector<u64> texture_names(materials.textures.size(), 0);
    for (std::size_t t = 0; t < materials.textures.size(); ++t) {
        const importers::ImportedTexture& texture = materials.textures[t];
        Result<keys::MapScopedKey> key = importers::texture_resource_key(level, texture_stem, texture);
        if (!key.has_value()) return Status(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
        texture_names[t] = static_cast<u64>(key.value().hash);
    }
    std::vector<bool> texture_used(materials.textures.size(), false);
    // Fission's and Gauss's lit rows have no colour setting: without a map of its own a plain material draws the row's dark grey.
    const auto bind_plain_colour = [&](importers::ImportedMaterial& material, const StockMaterial& family) -> Status {
        const Symbol64 input{family.base_input};
        const bool pictured = std::ranges::find(material.body.bindings, input, &model::TextureBinding::input_name) != material.body.bindings.end();
        if (pictured || takes_colour(family)) return {};
        Result<importers::ImportedTexture> plain = plain_colour_texture(material.body.bakecolor);
        if (!plain.has_value()) return Status(std::vector<Diagnostic>(plain.diagnostics().begin(), plain.diagnostics().end()));
        const Result<keys::MapScopedKey> key = importers::texture_resource_key(level, texture_stem, plain.value());
        if (!key.has_value()) return Status(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
        const auto same = std::ranges::find(texture_names, static_cast<u64>(key.value().hash));
        material.body.bindings.emplace_back().input_name = input;
        material.binding_textures.push_back(static_cast<int>(same - texture_names.begin()));
        if (same != texture_names.end()) return {};
        texture_names.push_back(static_cast<u64>(key.value().hash));
        texture_used.push_back(false);
        materials.textures.push_back(std::move(plain.value()));
        return {};
    };
    const auto pick_family = [&](const importers::ImportedMaterial& material) -> const StockMaterial* {
        if (!families.has_value()) return nullptr;
        const StockMaterial* family = nullptr;
        if (const std::optional<std::size_t> i = closest_family(families.value(), material)) family = &families.value()[*i];
        // See-through with no level row of its class, or glass with no level glass: other levels' rows behind the
        // cross-level swap's gates (F11 §4.8).
        if (material.alpha != importers::MaterialAlpha::Opaque && resource_catalog() && !detail::import_catalog_disabled()) {
            const bool blend = material.alpha == importers::MaterialAlpha::Blend;
            const bool fits = family && (blend ? family->blend_template : family->mask_template).has_value();
            if (!fits || (material.glass && !family->glass_template)) {
                std::optional<std::vector<StockMaterial>>& pool = blend ? catalog_blend : catalog_mask;
                if (!pool) pool = catalog_candidates(*resource_catalog(), stock_file_reader(), fetch, imported_vertex_elements(parts), level_lit_k(), blend);
                const std::optional<std::size_t> i = closest_family(*pool, material);
                if (i && (!fits || (*pool)[*i].glass_template)) family = &(*pool)[*i];
            }
        }
        return family;
    };
    const bool notes_unnamed = perf::mutant("import_no_subject");
    for (std::size_t m = 0; m < materials.materials.size(); ++m) {
        importers::ImportedMaterial& material = materials.materials[m];
        const auto note = [&](Severity severity, std::string code, std::string text) {
            out.notes.add({severity, std::move(code), std::move(text), notes_unnamed ? std::string() : material.name, {}});
        };
        std::optional<importers::ImportedMaterial> lit;   // the file's material as a lit surface, if no glowing row takes it
        if (material.unlit) {
            lit = material;
            importers::glow_from_base(material);
        }
        const StockMaterial* family = nullptr;
        if (m < keep_family.size() && keep_family[m] && families.has_value()) {
            const auto kept = std::ranges::find(families.value(), *keep_family[m], &StockMaterial::row);
            if (kept != families.value().end()) family = &*kept;
        }
        const bool family_kept = family != nullptr;
        if (!family_kept) family = pick_family(material);
        if (lit && family_kept) {
            if (!family->glow) material = std::move(*lit);   // the user kept a family that cannot glow
        } else if (lit && family && family->glow) {
            material.approximated.push_back("unlit as glowing (its colour is the glow)");
        } else if (lit) {
            material = std::move(*lit);
            family = pick_family(material);
            note(Severity::Info, "UI.IMPORT.UNLIT",
                 "'" + material.name + "' is unlit (shadeless) in the file, but no game material that glows fits this model, "
                 "so it imports as a lit surface.");
        }
        std::optional<TextureAlphaOffer> alpha_offer;
        if (family && material.alpha == importers::MaterialAlpha::Opaque && material.base_alpha != importers::TextureAlpha::None) {
            const bool cut_out = material.base_alpha == importers::TextureAlpha::Binary;
            if ((cut_out ? family->mask_template : family->blend_template).has_value()) {
                importers::ImportedMaterial with_alpha = material;
                with_alpha.alpha = cut_out ? importers::MaterialAlpha::Mask : importers::MaterialAlpha::Blend;
                with_alpha.alpha_cutoff = 0.5f;
                bind_to_family(with_alpha, *family);
                alpha_offer = TextureAlphaOffer{0, std::move(with_alpha.body), 0, 0, cut_out, material.name};
            }
        }
        if (family) {
            std::vector<std::string> bind_notes;
            if (std::optional<std::string> dropped = bind_to_family(material, *family, &bind_notes)) {
                note(Severity::Warning, material.glass ? "UI.IMPORT.TRANSMISSION" : "UI.IMPORT.ALPHA_OPAQUE", std::move(*dropped));
            } else if (material.glass) {
                material.approximated.push_back(family->glass_template ? "Transmission as the game's glass" : "Transmission as see-through");
            }
            for (std::string& text : bind_notes) note(Severity::Info, "UI.IMPORT.NORMAL_SCALE", std::move(text));
            if (Status s = bind_plain_colour(material, *family); !s.ok()) return s;
            family_of[m] = family->row;
        } else {
            material.body.bindings.clear();
            material.binding_textures.clear();
            note(Severity::Warning, "UI.IMPORT.NO_FAMILY",
                 "No shaderset in this level can take a base colour texture, so '" + material.name
                     + "' is placed untextured with the level's most used shaderset.");
        }
        // A re-import adds the file's new materials beside the ones it made before: a name already taken gets a suffix.
        Result<ResourceNameHash> key = import_name(level, base + "/mat/" + material.name + "_" + std::to_string(m));
        for (u32 again = 2; key.has_value() && resource_named(document(), model::ResourceKind::Material, static_cast<u64>(key.value())); ++again) {
            key = import_name(level, base + "/mat/" + material.name + "_" + std::to_string(m) + "_" + std::to_string(again));
        }
        if (!key.has_value()) return Status(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
        material_names[m] = static_cast<u64>(key.value());
        if (alpha_offer) {
            alpha_offer->material = material_names[m];
            alpha_offer->mattype = material.body.mattype;
            alpha_offer->blendmode = material.body.blendmode;
            note(Severity::Info, "UI.IMPORT.TEXTURE_ALPHA",
                 texture_alpha_sentence(material.name, alpha_offer->cut_out) + " Use the texture's alpha in Details changes that.");
            std::erase_if(texture_alpha_offers_, [&](const TextureAlphaOffer& o) { return o.material == alpha_offer->material; });
            texture_alpha_offers_.push_back(std::move(*alpha_offer));
        }
        for (Diagnostic& file_note : material.notes) {
            if (file_note.subject.empty() && !notes_unnamed) file_note.subject = material.name;
            out.notes.add(std::move(file_note));
        }
        if (!material.approximated.empty() || !material.dropped.empty()) {
            const auto joined = [](const std::vector<std::string>& words) {
                std::string text;
                for (const std::string& w : words) text += (text.empty() ? "" : ", ") + w;
                return text;
            };
            std::string line = "'" + material.name + "' keeps the file's values";
            if (!material.approximated.empty()) line += "; approximated: " + joined(material.approximated);
            if (!material.dropped.empty()) line += "; dropped: " + joined(material.dropped);
            note(Severity::Info, "UI.IMPORT.PROVENANCE", line + ".");
        }
        if (const std::optional<u64> game = importers::exported_game_material(material.name)) {
            out.exported_slots.emplace(material_names[m], *game);
        }
        std::vector<u64> refs;
        for (int t : material.binding_textures) {
            refs.push_back(t >= 0 && static_cast<std::size_t>(t) < texture_names.size() ? texture_names[static_cast<std::size_t>(t)] : 0);
            if (t >= 0 && static_cast<std::size_t>(t) < texture_used.size()) texture_used[static_cast<std::size_t>(t)] = true;
        }
        AddImportResources::Entry e;
        e.kind = model::ResourceKind::Material;
        e.name = key.value();
        e.body = material.body;
        e.refs = std::move(refs);
        out.entries.push_back(std::move(e));
    }
    // Textures go first, and only those a material still binds.
    std::vector<AddImportResources::Entry> textures;
    for (std::size_t t = 0; t < materials.textures.size(); ++t) {
        if (!texture_used[t]) continue;
        AddImportResources::Entry e;
        e.kind = model::ResourceKind::Texture;
        e.name = static_cast<ResourceNameHash>(texture_names[t]);
        e.body = std::move(materials.textures[t].body);
        textures.push_back(std::move(e));
    }
    out.entries.insert(out.entries.begin(), std::make_move_iterator(textures.begin()), std::make_move_iterator(textures.end()));
    return {};
}

namespace {

// Puts a record's band meshes after its near meshes, each group in its own order, carrying the slots and face
// overrides along, so record.meshes[i] is the near mesh that tier-0 part i of the file updates.
void bands_last(ImportSource& record, const std::unordered_set<u64>& bands) {
    std::vector<std::size_t> order;
    for (const bool band : {false, true}) {
        for (std::size_t i = 0; i < record.meshes.size(); ++i) {
            if (bands.contains(record.meshes[i]) == band) order.push_back(i);
        }
    }
    std::vector<u32> moved_to(record.meshes.size());
    std::vector<u64> meshes;
    std::vector<std::vector<u64>> slots;
    if (!record.slots.empty()) record.slots.resize(record.meshes.size());
    for (std::size_t k = 0; k < order.size(); ++k) {
        moved_to[order[k]] = static_cast<u32>(k);
        meshes.push_back(record.meshes[order[k]]);
        if (!record.slots.empty()) slots.push_back(std::move(record.slots[order[k]]));
    }
    record.meshes = std::move(meshes);
    record.slots = std::move(slots);
    for (FaceOverride& f : record.faces) {
        if (f.part < moved_to.size()) f.part = moved_to[f.part];
    }
}

model::FeatureOrigin lod_record(u64 band) {
    model::FeatureOrigin row;
    row.subject = model::FeatureOrigin::Subject::Resource;
    row.key = band;
    row.gate = std::string(feature_keys::kModelsLods);
    row.carry = evidence::carries(row.gate);
    return row;
}

}  // namespace

EditorController::ImportedLayout EditorController::imported_layout(const importers::ImportedModel& model) {
    ImportedLayout layout;
    layout.part_lod_tier = model.part_lod_tier;
    layout.objects = model.objects;
    layout.part_object = model.part_object;
    for (const int object : model.part_object) {
        const bool known = object >= 0 && static_cast<std::size_t>(object) < model.objects.size();
        layout.part_names.push_back(known ? model.objects[static_cast<std::size_t>(object)].name : std::string());
    }
    return layout;
}

Status EditorController::place_imported_model(std::string_view name, std::vector<model::MeshBody> parts,
                                              std::span<const Aabb> part_bounds, const Transform& at,
                                              ImportedMaterials materials, std::optional<ImportOrigin> origin,
                                              std::span<const importers::ImportedLight> lights, bool movable,
                                              codecs::CollisionShape shape, const ImportedLayout& layout) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before importing.");
    if (parts.empty() || parts.size() != part_bounds.size()) {
        return refuse("UI.IMPORT.EMPTY", "The imported model has no geometry to place.");
    }
    const std::string& level = session_.settings().level_name;
    std::unordered_set<u64> taken;
    for (const model::Resource& r : document().resources) taken.insert(static_cast<u64>(r.name));
    // A removed import's names stay taken while an undo can bring its resources back.
    for (const ImportSource& s : import_sources_) taken.insert(s.meshes.begin(), s.meshes.end());

    const bool lods = std::ranges::any_of(layout.part_lod_tier, [](u32 tier) { return tier > 0; });
    std::vector<int> near_of(parts.size(), -1);
    std::vector<ResourceNameHash> band_names(parts.size());
    if (lods) {
        if (Status matched = match_lod_parts(layout, parts.size(), near_of); !matched.ok()) return matched;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (near_of[i] < 0 || bounding_radius(parts[static_cast<std::size_t>(near_of[i])].positions) > 0.f) continue;
            return refuse("UI.IMPORT.LOD_NO_SIZE", "\"" + object_name_of(layout, i) + "\" has no size, so its levels of detail have "
                                                  "no distance to switch at.");
        }
        u32 serial = 0;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (near_of[i] < 0) continue;
            u64 hash = 0;
            do {
                Result<keys::MapScopedKey> key = keys::map_scoped(level, "fw_models/" + std::to_string(++serial));
                if (!key.has_value()) return Status(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
                hash = static_cast<u64>(key.value().hash);
            } while (!taken.insert(hash).second);
            band_names[i] = static_cast<ResourceNameHash>(hash);
        }
    }

    // A second import under the same name gets a numbered name instead of replacing the first.
    std::vector<ResourceNameHash> names;
    std::string base;   // the numbered name the meshes took; textures and materials sit under it
    for (u32 attempt = 1; names.empty(); ++attempt) {
        const std::string stem = "model/" + std::string(name) + (attempt == 1 ? "" : "_" + std::to_string(attempt));
        std::vector<ResourceNameHash> candidate;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (near_of[i] >= 0) {
                candidate.push_back(band_names[i]);
                continue;
            }
            const std::string local = parts.size() == 1 ? stem : stem + "/part" + std::to_string(i + 1);
            Result<keys::MapScopedKey> key = keys::map_scoped(level, local);
            if (!key.has_value()) return Status(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
            const auto hash = static_cast<u64>(key.value().hash);
            if (taken.contains(hash)) break;
            candidate.push_back(static_cast<ResourceNameHash>(hash));
        }
        if (candidate.size() == parts.size()) {
            names = std::move(candidate);
            base = stem;
        }
    }

    // The model's materials: each bound to the level's closest stock family, the parts' shaderset
    // rows pinned to the family of their first material.
    std::optional<ImportSource> record;
    if (origin) {
        std::vector<const model::MeshBody*> bodies;
        for (const model::MeshBody& part : parts) bodies.push_back(&part);
        record = ImportSource{base.substr(std::string_view("model/").size()), std::move(*origin),
                              std::vector<u64>(names.size()), geometry_hash(bodies)};
        for (std::size_t i = 0; i < names.size(); ++i) record->meshes[i] = static_cast<u64>(names[i]);
        note_blockout_revision(*record);
    }
    std::vector<AddImportResources::Entry> entries;
    std::vector<std::optional<importers::ShadersetRow>> part_row(parts.size());
    Status notes;
    // A submesh with no source material draws with one authored default material: Load indexes the
    // model's material table unconditionally and neither binary has a fallback material.
    materials.part_submesh_materials.resize(parts.size());
    int default_material = -1;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        std::vector<int>& of_part = materials.part_submesh_materials[i];
        of_part.resize(parts[i].submeshes.size(), -1);
        for (int& m : of_part) {
            if (m >= 0 && static_cast<std::size_t>(m) < materials.materials.size()) continue;
            if (default_material < 0) {
                default_material = static_cast<int>(materials.materials.size());
                materials.materials.push_back(importers::default_imported_material());
            }
            m = default_material;
        }
    }
    ImportMaterialSet made;
    if (!materials.materials.empty()) {
        if (Status s = build_import_materials(name, base, materials, parts, made); !s.ok()) return s;
        for (const Diagnostic& d : made.notes.diagnostics()) notes.add(d);
        entries = std::move(made.entries);
        const std::vector<u64>& material_names = made.material_names;
        const std::vector<std::optional<importers::ShadersetRow>>& family_of = made.family_of;
        if (record) {
            for (std::size_t m = 0; m < material_names.size(); ++m) record->materials.emplace_back(material_names[m], materials.materials[m].name);
            record->slots.resize(parts.size());
        }
        for (std::size_t i = 0; i < parts.size() && i < materials.part_submesh_materials.size(); ++i) {
            std::vector<u64> refs;
            for (int m : materials.part_submesh_materials[i]) {
                const bool valid = m >= 0 && static_cast<std::size_t>(m) < material_names.size();
                refs.push_back(valid ? material_names[static_cast<std::size_t>(m)] : 0);
                if (record) record->slots[i].push_back(refs.back());
                if (valid && !part_row[i]) part_row[i] = family_of[static_cast<std::size_t>(m)];
            }
            AddImportResources::Entry e;
            e.kind = model::ResourceKind::Mesh;
            e.refs = std::move(refs);
            entries.push_back(std::move(e));
        }
    }

    // The record keeps how this placement is made, so a copy can be placed the same way after every one is deleted.
    PlacementTemplate placement{movable, {}, std::vector<importers::ImportedLight>(lights.begin(), lights.end())};
    for (const std::optional<importers::ShadersetRow>& row : part_row) {
        placement.parts.push_back({{codecs::CollisionPreset::BlockAll, codecs::stock_surface_types().front().symbol}, row});
    }
    std::vector<u64> mesh_names;
    std::vector<const model::MeshBody*> part_bodies;
    std::vector<std::string> object_names(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        mesh_names.push_back(static_cast<u64>(names[i]));
        part_bodies.push_back(near_of[i] < 0 ? &parts[i] : nullptr);   // a level of detail draws through its near part
        object_names[i] = object_name_of(layout, i);
    }
    Result<std::vector<persist::ActorTemplate>> built = import_templates(name, mesh_names, part_bodies, part_bounds, placement, object_names);
    if (!built.has_value()) return Status(diagnostics_of(built));
    std::vector<persist::ActorTemplate> templates = std::move(built.value());
    if (record) record->placement = std::move(placement);
    Result<ImportTree> grown = import_tree(name, layout, part_bodies, movable, templates);
    if (!grown.has_value()) return Status(diagnostics_of(grown));
    const ImportTree& tree = grown.value();

    std::vector<std::vector<u64>> lod_refs(parts.size());
    if (lods) attach_lod_bands(parts, near_of, layout, names, materials.part_submesh_materials, lod_refs);
    // Mesh entries were opened above only when the model brought materials; fill or add them now.
    std::size_t mesh_entry = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        while (mesh_entry < entries.size() && entries[mesh_entry].kind != model::ResourceKind::Mesh) ++mesh_entry;
        if (mesh_entry < entries.size()) {
            entries[mesh_entry].name = names[i];
            entries[mesh_entry].body = std::move(parts[i]);
            entries[mesh_entry].lod_refs = std::move(lod_refs[i]);
            ++mesh_entry;
            continue;
        }
        AddImportResources::Entry e;
        e.kind = model::ResourceKind::Mesh;
        e.name = names[i];
        e.body = std::move(parts[i]);
        e.lod_refs = std::move(lod_refs[i]);
        entries.push_back(std::move(e));
        mesh_entry = entries.size();
    }
    AddImportResources add_resources(std::move(entries));
    session_.commands().run_bulk(add_resources, std::chrono::milliseconds(8));
    publish_changes();
    if (record) import_sources_.push_back(std::move(*record));

    std::unordered_set<u32> known;
    for (const model::Actor& a : document().actors) known.insert(static_cast<u32>(a.id));
    // Each part is added against the Document the previous one left (slots, the static-instance
    // table), so the parts are applied one by one under a shared key rather than as a compound.
    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    constexpr std::string_view kShapePrefix = "blockout_";
    const std::string label = name.starts_with(kShapePrefix) ? "Add " + plain_object_name(name.substr(kShapePrefix.size())) : "Import " + std::string(name);
    // Objects are named on the map being made, as every other placement names them; the resources stay keyed by the level.
    const std::string& object_scope = session_.map_name().empty() ? level : session_.map_name();
    Status status;
    std::size_t applied = 0;
    std::vector<ActorId> placed;   // per template, in template order
    for (const persist::ActorTemplate& tmpl : templates) {
        Result<persist::AuthoredCommand> authored = persist::author_add(document(), tmpl, at, object_scope);
        if (authored.has_value()) {
            authored.value().command = std::make_unique<GroupedStep>(std::move(authored.value().command), key, label);
        }
        const Status one = apply_authored(std::move(authored), "import");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        if (!one.ok()) break;
        ++applied;
        // Each template adds one object; scanning from the newest finds it at once.
        const auto added = std::find_if(document().actors.rbegin(), document().actors.rend(),
                                       [&](const model::Actor& a) { return !known.contains(static_cast<u32>(a.id)); });
        if (added == document().actors.rend()) break;
        known.insert(static_cast<u32>(added->id));
        placed.push_back(added->id);
    }
    if (status.ok() && placed.size() != templates.size()) {
        status.add({Severity::Blocking, "UI.IMPORT.GROUP_PARTS", "The model's placed objects could not be found to group them; nothing was placed.", {}, {}});
    }
    if (status.ok()) {
        std::vector<std::vector<ActorId>> children(templates.size());
        for (std::size_t t = 0; t < templates.size(); ++t) {
            if (tree.parent[t] >= 0) children[static_cast<std::size_t>(tree.parent[t])].push_back(placed[t]);
        }
        for (std::size_t t = 0; t < children.size() && status.ok(); ++t) {
            if (children[t].empty()) continue;
            Result<persist::AuthoredCommand> parented = persist::author_reparent(document(), children[t], placed[t]);
            if (parented.has_value()) {
                parented.value().command = std::make_unique<GroupedStep>(std::move(parented.value().command), key, label);
            }
            const Status one = apply_authored(std::move(parented), "import");
            for (const Diagnostic& d : one.diagnostics()) status.add(d);
        }
    }
    std::vector<ActorId> drawn;   // the objects that draw a part: empties and the root take no collision
    for (std::size_t t = 0; t < placed.size(); ++t) {
        if (tree.draws[t]) drawn.push_back(placed[t]);
    }
    if (status.ok() && !placed.empty()) {
        const Status lit = add_imported_lights(lights, placed.front(), key, label);
        for (const Diagnostic& d : lit.diagnostics()) status.add(d);
    }
    // Exact is what a part without the field reads as, so it writes nothing.
    if (status.ok() && shape != codecs::CollisionShape::Exact) {
        const CollisionFieldEdit edit{codecs::collision_shape_field(),
                                      model::FieldValue{registry::ValueKind::U32, static_cast<u32>(shape)}};
        const Status shaped = author_collision(drawn, {&edit, 1}, label, key);
        for (const Diagnostic& d : shaped.diagnostics()) status.add(d);
    }
    if (status.ok() && lods) {
        std::vector<model::FeatureOrigin> records;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (near_of[i] >= 0) records.push_back(lod_record(static_cast<u64>(names[i])));
        }
        if (std::optional<persist::AuthoredCommand> step = persist::author_set_feature_origins(document(), records, {}, label)) {
            const Status recorded = apply_grouped(Result<persist::AuthoredCommand>(std::move(*step)), key, label, "import");
            for (const Diagnostic& d : recorded.diagnostics()) status.add(d);
        }
    }
    if (!status.ok()) {
        if (applied > 0) undo();   // a model is placed whole or not at all
        return status;
    }
    select(placed, SelectMode::Replace);
    for (const Diagnostic& d : relink_game_materials(placed, made.exported_slots).diagnostics()) notes.add(d);
    for (const Diagnostic& d : notes.diagnostics()) status.add(d);
    return status;
}

namespace {

// The shaderset row an import's part was pinned to, once no object draws it: the row its model still has in the
// level's table, else the most used row whose inputs its first material binds (the import renamed the material's
// inputs to its family's own). nullopt takes the level's most used row, as an import with no family does.
std::optional<importers::ShadersetRow> unused_import_row(const model::Document& doc, const model::MeshBody& part, u64 mesh,
                                                         std::span<const importers::ShadersetRowUser> users,
                                                         std::span<const StockMaterial> families) {
    if (const auto user = std::ranges::find(users, mesh, &importers::ShadersetRowUser::model); user != users.end()) return user->row;
    const auto material = std::ranges::find(doc.resources, part.submeshes.front().material, &model::Resource::id);
    const model::MaterialBody* body = material != doc.resources.end() ? std::get_if<model::MaterialBody>(&material->body) : nullptr;
    if (body == nullptr) return std::nullopt;
    const auto binds = [body](u64 input) {
        return input != 0 && std::ranges::any_of(body->bindings, [input](const model::TextureBinding& b) {
                   return static_cast<u64>(b.input_name) == input;
               });
    };
    std::optional<importers::ShadersetRow> best;
    int best_score = 0;
    for (const StockMaterial& f : families) {   // most used first: a tie keeps the more used row
        if (!binds(f.base_input)) continue;
        const int score = 4 + (binds(f.normal_input) ? 2 : 0) + (binds(f.data_input) ? 1 : 0);
        if (score > best_score) {
            best = f.row;
            best_score = score;
        }
    }
    return best;
}

// One static object per part of an import no object draws, as the import authors its first placement: the part's
// mesh with its own materials, Block All collision on the first stock surface, unbaked until the next bake.
// A part whose mesh has no geometry in the Document is left out.
Result<std::vector<persist::ActorTemplate>> unused_import_templates(const model::Document& doc, std::span<const u64> meshes,
                                                                    std::string_view name, const ShadersetBytes& bytes) {
    using Out = std::vector<persist::ActorTemplate>;
    std::vector<importers::ShadersetRowUser> users;
    if (Result<std::vector<importers::ShadersetRowUser>> listed = importers::level_shaderset_row_users(doc); listed.has_value()) {
        users = std::move(listed.value());
    }
    std::vector<StockMaterial> families;
    if (Result<std::vector<StockMaterial>> listed = stock_materials(doc, bytes); listed.has_value()) families = std::move(listed.value());
    std::unordered_set<u32> band_meshes;
    for (const model::Resource& r : doc.resources) {
        if (const auto* body = std::get_if<model::MeshBody>(&r.body)) {
            for (const model::MeshLodBand& band : body->lod_tiers) band_meshes.insert(static_cast<u32>(band.mesh));
        }
    }
    Out out;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        const auto resource = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return static_cast<u64>(r.name) == meshes[i]; });
        const model::MeshBody* part = resource != doc.resources.end() ? std::get_if<model::MeshBody>(&resource->body) : nullptr;
        if (part == nullptr || part->positions.empty() || part->submeshes.empty()) continue;
        if (band_meshes.contains(static_cast<u32>(resource->id))) continue;   // drawn through its near mesh
        Aabb bounds{part->positions.front(), part->positions.front()};
        for (const Vec3& p : part->positions) {
            bounds.lo = {std::min(bounds.lo.x, p.x), std::min(bounds.lo.y, p.y), std::min(bounds.lo.z, p.z)};
            bounds.hi = {std::max(bounds.hi.x, p.x), std::max(bounds.hi.y, p.y), std::max(bounds.hi.z, p.z)};
        }
        Result<std::vector<model::ComponentInstance>> components =
            importers::mesh::static_mesh_components(static_cast<ResourceNameHash>(meshes[i]), bounds);
        if (!components.has_value()) return Result<Out>(diagnostics_of(components));
        for (model::ComponentInstance& comp : components.value()) {
            if (comp.system == codecs::static_instance_system()) {
                codecs::set_imported_collision(comp, {codecs::CollisionPreset::BlockAll, codecs::stock_surface_types().front().symbol});
            }
        }
        persist::ActorTemplate tmpl;
        tmpl.name = meshes.size() == 1 ? std::string(name) : std::string(name) + "_part_" + std::to_string(i + 1);
        tmpl.components = std::move(components.value());
        tmpl.closure = importers::document_mesh_closure(meshes[i], static_cast<u32>(part->submeshes.size()),
                                                        static_cast<u32>(part->positions.size()),
                                                        unused_import_row(doc, *part, meshes[i], users, families));
        out.push_back(std::move(tmpl));
    }
    return Result<Out>(std::move(out));
}

}  // namespace

Status EditorController::place_import_instance(std::span<const u64> meshes, std::string_view name, Vec3 at, bool with_lights) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (!ops_.add_template || !ops_.reparent) return refuse("UI.EDIT.UNAVAILABLE", "Placing is not available in this build.");
    const model::Document& doc = document();
    std::unordered_map<u64, std::vector<const model::Actor*>> drawn_by;
    for (const model::Actor& a : doc.actors) {
        if (const u64 mesh = actor_model_asset(a); mesh != 0) drawn_by[mesh].push_back(&a);
    }
    // Each part is copied from the placement nearest the first copied part, under the same parent when it can be.
    const model::Actor* lead = nullptr;
    std::vector<const model::Actor*> donors;
    std::size_t undrawn = 0;
    for (const u64 mesh : meshes) {
        const auto users = drawn_by.find(mesh);
        if (users == drawn_by.end()) {
            ++undrawn;
            continue;
        }
        const model::Actor* donor = users->second.front();
        if (lead == nullptr) {
            lead = donor;
        } else {
            const auto rank = [&](const model::Actor* a) {
                const f32 dx = a->transform.pos.x - lead->transform.pos.x, dy = a->transform.pos.y - lead->transform.pos.y,
                          dz = a->transform.pos.z - lead->transform.pos.z;
                return std::pair{a->parent != lead->parent, dx * dx + dy * dy + dz * dz};
            };
            donor = *std::ranges::min_element(users->second, {}, rank);
        }
        donors.push_back(donor);
    }
    // The import's own template: how its first placement was made. Copied out, as placing changes the controller.
    std::optional<PlacementTemplate> placement;
    std::unordered_map<u64, u64> game_of;   // the import's material resource -> the game material its name gives
    if (const auto record = std::ranges::find(import_sources_, name, &ImportSource::name); record != import_sources_.end()) {
        if (!record->placement && !donors.empty()) capture_import_placements();
        if (record->placement && std::ranges::equal(record->meshes, meshes)) placement = record->placement;
        for (const auto& [material, source_name] : record->materials) {
            if (const std::optional<u64> game = importers::exported_game_material(source_name)) game_of.emplace(material, *game);
        }
    }
    std::vector<persist::ActorTemplate> made;
    std::vector<std::optional<std::size_t>> parents;
    std::vector<std::vector<importers::ImportedLight>> lights_of;   // per template, attached to its copy
    Transform pose;
    Status notes;
    bool from_template = false;
    if (donors.empty() && placement) {
        // Every placement was deleted: a new one made as the import made its first, from the import's own resources.
        std::vector<const model::MeshBody*> bodies(meshes.size(), nullptr);
        std::vector<Aabb> bounds(meshes.size());
        std::size_t kept = 0;
        for (std::size_t i = 0; i < meshes.size(); ++i) {
            const auto resource = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return static_cast<u64>(r.name) == meshes[i]; });
            const model::MeshBody* part = resource != doc.resources.end() ? std::get_if<model::MeshBody>(&resource->body) : nullptr;
            if (part == nullptr || part->positions.empty() || part->submeshes.empty()) continue;
            bodies[i] = part;
            bounds[i] = positions_bounds(*part);
            ++kept;
        }
        if (kept == 0) return refuse("UI.PLACE.IMPORT_EMPTY", std::string(name) + " has no geometry left to place.");
        Result<std::vector<persist::ActorTemplate>> built = import_templates(name, meshes, bodies, bounds, *placement);
        if (!built.has_value()) return Status(diagnostics_of(built));
        made = std::move(built.value());
        parents.assign(made.size(), std::nullopt);
        if (placement->movable) std::fill(parents.begin() + 1, parents.end(), std::optional<std::size_t>(0));
        lights_of.resize(made.size());
        if (with_lights) lights_of.front() = placement->lights;
        if (kept < meshes.size()) {
            notes.add({Severity::Warning, "UI.PLACE.IMPORT_PARTS",
                       std::to_string(meshes.size() - kept) + " of " + std::string(name)
                           + "'s parts have no geometry in the project and were left out.", {}, {}});
        }
        pose.pos = at;
        from_template = true;
    } else if (donors.empty()) {
        // Every placement was deleted: a new one from the import's own resources, as the import made its first.
        Result<std::vector<persist::ActorTemplate>> fresh = unused_import_templates(
            doc, meshes, name, [this](u64 s, std::vector<u8>& out) { return shaderset_bytes(s, out); });
        if (!fresh.has_value()) return Status(diagnostics_of(fresh));
        if (fresh.value().empty()) return refuse("UI.PLACE.IMPORT_EMPTY", std::string(name) + " has no geometry left to place.");
        made = std::move(fresh.value());
        parents.assign(made.size(), std::nullopt);
        lights_of.resize(made.size());
        if (made.size() < meshes.size()) {
            notes.add({Severity::Warning, "UI.PLACE.IMPORT_PARTS",
                       std::to_string(meshes.size() - made.size()) + " of " + std::string(name)
                           + "'s parts have no geometry in the project and were left out.", {}, {}});
        }
        if (with_lights) {
            notes.add({Severity::Warning, "UI.PLACE.IMPORT_NO_LIGHTS",
                       "No placement of " + std::string(name) + " is left to copy the file's lights from; re-import the file to get them back.",
                       {}, {}});
        }
        pose.pos = at;
    } else {
        // A movable import's parts sit under a root that draws nothing; the copy gets its own root.
        const model::Actor* root = nullptr;
        if (lead->parent && !importers::static_model_of(*lead)) {
            const model::Actor* parent = model::find_actor(doc, *lead->parent);
            if (parent != nullptr && actor_model_asset(*parent) == 0) root = parent;
        }
        if (root != nullptr) donors.insert(donors.begin(), root);
        for (std::size_t i = 0; i < donors.size(); ++i) {
            Result<persist::ActorTemplate> tmpl = persist::template_from_actor(doc, donors[i]->id);
            if (!tmpl.has_value()) return Status(diagnostics_of(tmpl));
            tmpl.value().from_this_level = true;
            made.push_back(std::move(tmpl.value()));
            parents.push_back(root != nullptr && i > 0 ? std::optional<std::size_t>(0) : std::nullopt);
        }
        // The file's lights sit on the import's first object, local to it; read before the Document grows.
        lights_of.resize(donors.size());
        if (with_lights && placement) {
            lights_of.front() = placement->lights;   // the file's own, not a light attached to a copy by hand
        } else if (with_lights) {
            std::unordered_map<u32, std::size_t> donor_index;
            for (std::size_t i = 0; i < donors.size(); ++i) donor_index.emplace(static_cast<u32>(donors[i]->id), i);
            for (const model::SceneLight& light : doc.lights) {
                if (!light.attached_to) continue;
                if (const auto it = donor_index.find(static_cast<u32>(*light.attached_to)); it != donor_index.end()) {
                    lights_of[it->second].push_back({light.name, model::read_fields(light), light.pose});
                }
            }
        }
        if (undrawn > 0) {
            notes.add({Severity::Warning, "UI.PLACE.IMPORT_PARTS",
                       std::to_string(undrawn) + " of " + std::string(name) + "'s parts are used by no object and were left out of the copy.",
                       {}, {}});
        }
        // Every part lands on the same pose, as an import places them.
        pose = (root != nullptr ? root : lead)->transform;
        pose.pos = at;
    }
    std::vector<const persist::ActorTemplate*> templates;
    for (const persist::ActorTemplate& t : made) templates.push_back(&t);
    const std::string level = session_.settings().level_name;
    const std::string label = "Place " + std::string(name);
    std::vector<ActorId> placed_ids;
    const auto attach_lights = [&](std::span<const ActorId> placed, CommandId key) {
        placed_ids.assign(placed.begin(), placed.end());
        Status lit;
        for (std::size_t i = 0; i < lights_of.size() && i < placed.size(); ++i) {
            if (lights_of[i].empty()) continue;
            const Status one = add_imported_lights(lights_of[i], placed[i], key, label);
            for (const Diagnostic& d : one.diagnostics()) lit.add(d);
            if (!one.ok()) break;
        }
        return lit;
    };
    Status status = place_linked(templates, [&](std::size_t i) { return ops_.add_template(document(), made[i], pose); }, parents,
                                 label, persist::source_level(document(), level), attach_lights);
    if (status.ok()) {
        // A copy made from a placement already draws its game materials; one made from the template relinks as import does.
        if (from_template) {
            for (const Diagnostic& d : relink_game_materials(placed_ids, game_of).diagnostics()) notes.add(d);
        }
        for (const Diagnostic& d : notes.diagnostics()) status.add(d);
    }
    return status;
}

Status EditorController::add_imported_lights(std::span<const importers::ImportedLight> lights, ActorId owner,
                                             CommandId key, const std::string& label) {
    Status status;
    if (lights.empty()) return status;
    if (edit_map_name(true).empty()) {
        status.add({Severity::Warning, "UI.IMPORT.LIGHTS_NEED_MAP_NAME",
                    "The model's " + std::to_string(lights.size()) + " lights were not added: a light's id is minted from the map's name, "
                    "and this level has none yet. Name the map in Level rules first.", {}, {}});
        return status;
    }
    const PublishOnce once(hold_publish_, [this] { publish_changes(); });
    for (const importers::ImportedLight& light : lights) {
        Result<persist::AuthoredCommand> authored = author_imported_light(light, owner, label);
        if (authored.has_value()) {
            authored.value().command = std::make_unique<GroupedStep>(std::move(authored.value().command), key, label);
        }
        const Status one = apply_authored(std::move(authored), "import light");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        if (!one.ok()) break;
    }
    return status;
}

Status EditorController::set_reflection_probes(const bakes::ProbeSet& set, std::string label) {
    model::ProbeSetBody body = bakes::probe_set_body(set);
    for (const model::Resource& r : document().resources) {
        if (r.kind == model::ResourceKind::ReflectionProbeSet && r.name == bakes::probe_set_resource_name()) {
            const persist::ResourceChange change{r.id, std::move(body)};
            return apply_authored(persist::author_resource_set(document(), std::span(&change, 1), label), "probe fit");
        }
    }
    return apply_authored(persist::author_resource_add(document(), model::ResourceKind::ReflectionProbeSet,
                                                       bakes::probe_set_resource_name(), std::move(body), label),
                          "probe fit");
}

Status EditorController::remove_reflection_probes() {
    for (const model::Resource& r : document().resources) {
        if (r.kind == model::ResourceKind::ReflectionProbeSet && r.name == bakes::probe_set_resource_name()) {
            const persist::ResourceChange change{r.id, std::nullopt};
            return apply_authored(persist::author_resource_set(document(), std::span(&change, 1), "Use the original reflections"),
                                  "probe removal");
        }
    }
    return {};
}

namespace {

std::optional<bakes::ProbeSet> own_probe_set_with(const model::Document& document, u32 row, Status& status) {
    if (const model::ProbeSetBody* body = bakes::document_probe_set(document)) {
        bakes::ProbeSet set = bakes::probe_set_from_body(*body);
        if (row < set.probes.size() && row < set.parallax.size()) return set;
    }
    status.add({Severity::Blocking, "UI.PROBE.ROW", "That reflection point is no longer in the level.", {}, {}});
    return std::nullopt;
}

}  // namespace

Status EditorController::move_reflection_probe(u32 row, Vec3 position) {
    Status status;
    std::optional<bakes::ProbeSet> set = own_probe_set_with(document(), row, status);
    if (!set) return status;
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) {
        status.add({Severity::Blocking, "UI.PROBE.POSITION", "A reflection point needs a real position.", {}, {}});
        return status;
    }
    const Vec3 from = set->probes[row].position;
    Obb&       box = set->parallax[row];
    box.pos = {box.pos.x + position.x - from.x, box.pos.y + position.y - from.y, box.pos.z + position.z - from.z};
    set->probes[row].position = position;
    return set_reflection_probes(*set, "Move reflection point");
}

Status EditorController::set_reflection_probe_extent(u32 row, Vec3 half) {
    Status status;
    std::optional<bakes::ProbeSet> set = own_probe_set_with(document(), row, status);
    if (!set) return status;
    if (!(half.x > 0.f && half.y > 0.f && half.z > 0.f) || !std::isfinite(half.x + half.y + half.z)) {
        status.add({Severity::Blocking, "UI.PROBE.EXTENT", "A reflection point's box needs a positive size.", {}, {}});
        return status;
    }
    set->parallax[row].half = half;
    return set_reflection_probes(*set, "Resize reflection point box");
}

Status EditorController::delete_reflection_probe(u32 row) {
    Status status;
    std::optional<bakes::ProbeSet> set = own_probe_set_with(document(), row, status);
    if (!set) return status;
    set->probes.erase(set->probes.begin() + row);
    set->parallax.erase(set->parallax.begin() + row);
    for (u32 i = row; i < set->probes.size(); ++i) set->probes[i].index = i;
    status = set_reflection_probes(*set, "Delete reflection point");
    if (status.ok()) select_scene_object(std::nullopt);
    return status;
}

std::vector<EditorController::TextureAlphaOffer> EditorController::texture_alpha_offers() const {
    std::vector<TextureAlphaOffer> out;
    if (!session_.is_open()) return out;
    for (const TextureAlphaOffer& offer : texture_alpha_offers_) {
        const model::Resource* r = resource_named(document(), model::ResourceKind::Material, offer.material);
        const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
        if (body != nullptr && body->mattype == offer.mattype && body->blendmode == offer.blendmode) out.push_back(offer);
    }
    return out;
}

Status EditorController::use_texture_alpha(u64 material) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const auto offer = std::ranges::find_if(texture_alpha_offers_, [&](const TextureAlphaOffer& o) { return o.material == material; });
    const model::Resource* r = resource_named(document(), model::ResourceKind::Material, material);
    const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
    if (offer == texture_alpha_offers_.end() || body == nullptr || body->mattype != offer->mattype || body->blendmode != offer->blendmode) {
        return refuse("UI.IMPORT.NO_TEXTURE_ALPHA", "That material no longer draws as imported, so there is no texture alpha to use.");
    }
    model::MaterialBody next = *body;
    next.mattype = offer->body.mattype;
    next.blendmode = offer->body.blendmode;
    next.flags = offer->body.flags;
    for (const model::MaterialParam& p : offer->body.params) {
        if (std::none_of(next.params.begin(), next.params.end(), [&](const model::MaterialParam& q) { return q.name == p.name; })) next.params.push_back(p);
    }
    return write_material_route(*this, r->id, std::move(next), "Use the texture's alpha");
}

std::vector<EditorController::KeptEditsOffer> EditorController::kept_edits_offers() const {
    std::vector<KeptEditsOffer> out;
    if (!session_.is_open()) return out;
    for (const KeptEditsOffer& offer : kept_edits_offers_) {
        const model::Resource* r = resource_named(document(), model::ResourceKind::Material, offer.material);
        const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
        if (body != nullptr && body->user_edited == offer.kept) out.push_back(offer);
    }
    return out;
}

Status EditorController::use_file_values(u64 material) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const auto offer = std::ranges::find_if(kept_edits_offers_, [&](const KeptEditsOffer& o) { return o.material == material; });
    const model::Resource* r = resource_named(document(), model::ResourceKind::Material, material);
    const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
    if (offer == kept_edits_offers_.end() || body == nullptr || body->user_edited != offer->kept) {
        return refuse("UI.REIMPORT.NO_FILE_VALUES", "That material's edits changed since its re-import, so there are no file values to take.");
    }
    model::MaterialBody next = offer->file;
    next.label = body->label;
    next.look = body->look;
    next.user_edited.clear();
    return write_material_route(*this, r->id, std::move(next), "Use the file's values");
}

void EditorController::record_face_overrides(u64 mesh, std::span<const FaceOverride> faces, bool add) {
    for (ImportSource& s : import_sources_) {
        const auto part = std::ranges::find(s.meshes, mesh);
        if (part == s.meshes.end()) continue;
        for (FaceOverride f : faces) {
            f.part = static_cast<u32>(part - s.meshes.begin());
            const auto same = [&](const FaceOverride& o) { return o.part == f.part && o.triangle_key == f.triangle_key && o.back_face == f.back_face; };
            if (!add && std::ranges::none_of(s.faces, same)) continue;
            std::erase_if(s.faces, [&](const FaceOverride& o) { return o.part == f.part && o.triangle_key == f.triangle_key && o.back_face == f.back_face; });
            s.faces.push_back(f);
        }
        std::ranges::stable_sort(s.faces, [](const FaceOverride& a, const FaceOverride& b) {
            return std::tie(a.part, a.back_face, a.material) < std::tie(b.part, b.back_face, b.material);
        });
    }
}

namespace {

constexpr f32 kMaxCustomSoundSeconds = 60.f;

std::vector<Diagnostic> diagnostics_of(const Status& status) {
    return std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end());
}

std::string first_diagnostic(std::span<const Diagnostic> diagnostics) {
    return diagnostics.empty() ? std::string("unknown error") : diagnostics.front().message;
}

}  // namespace

void EditorController::remove_deleted_custom_wavs() {
    const CustomSoundSet&       set = session_.custom_sounds();
    const std::filesystem::path project = session_.project_path();
    // Another map in the folder, or a kept version of this one, may play it too.
    if (another_map_beside(project) || !persist::list_versions(project).empty()) custom_wavs_to_delete_.clear();
    for (const std::filesystem::path& wav : custom_wavs_to_delete_) {
        // After a Save As elsewhere the old folder's WAV still belongs to the project saved there.
        const bool this_project = wav.parent_path().parent_path() == set.project_dir;
        const bool still_used = std::ranges::any_of(set.sounds, [&](const CustomSound& s) { return set.wav_path(s) == wav; });
        std::error_code ec;
        if (this_project && !still_used) std::filesystem::remove(wav, ec);
    }
    custom_wavs_to_delete_.clear();
}

namespace {

quest::QuestExportPaths quest_id_paths(const EditorSession& session, const std::filesystem::path& quest_data) {
    return {quest_data, session.corpus().parent_path(), quest_export_cache_dir()};
}

struct CustomBankIds {
    std::string seed;
    u32         id{};
    u64         name{};
};
using NamedSoundIds = std::vector<std::pair<std::string, CustomSoundIds>>;

// The project's sound ids live in the CustomSoundSet, not the Document, so Regenerate's undo step carries them.
class CustomSoundIdsCommand final : public model::Command {
public:
    CustomSoundIdsCommand(EditorSession& session, NamedSoundIds before, NamedSoundIds after, CustomBankIds bank_before,
                          CustomBankIds bank_after, std::string label)
        : session_(session), before_(std::move(before)), after_(std::move(after)), bank_before_(std::move(bank_before)),
          bank_after_(std::move(bank_after)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor&) override { write(after_, bank_after_); }
    void        revert(model::DocumentEditor&) override { write(before_, bank_before_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof *this + (before_.size() + after_.size()) * sizeof(NamedSoundIds::value_type); }

private:
    void write(const NamedSoundIds& sounds, const CustomBankIds& bank) {
        CustomSoundSet& set = session_.custom_sounds();
        for (const auto& [name, ids] : sounds) {
            const auto it = std::ranges::find(set.sounds, name, &CustomSound::name);
            if (it != set.sounds.end()) it->ids = ids;   // a sound deleted since is skipped
        }
        if (!set.sounds.empty()) {
            set.bank_seed = bank.seed;
            set.bank_id = bank.id;
            set.bank_name = bank.name;
        }
        session_.custom_sounds_changed();
        install_custom_sound_events(custom_sound_events(set));
    }

    EditorSession& session_;
    NamedSoundIds  before_, after_;
    CustomBankIds  bank_before_, bank_after_;
    std::string    label_;
};

void add_id_changes(std::vector<SoundIdChange>& out, const std::string& sound, const CustomSoundIds& from, const CustomSoundIds& to) {
    const auto add = [&](const char* role, u32 a, u32 b) {
        if (a != b) out.push_back({sound, role, a, b});
    };
    add("sound", from.sound, to.sound);
    add("media", from.media, to.media);
    add("event", from.event, to.event);
    add("action", from.action, to.action);
    add("attenuation", from.attenuation, to.attenuation);
}

}  // namespace

Result<const CustomSound*> EditorController::import_custom_sound(const std::filesystem::path& wav, std::string_view requested_name,
                                                                 const std::filesystem::path& quest_data) {
    namespace fs = std::filesystem;
    namespace ww = codecs::wwise;
    if (edit_locked()) return diagnostics_of(refuse_locked());
    if (!session_.is_open()) return diagnostics_of(refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing."));
    if (session_.project_path().empty()) {
        return diagnostics_of(refuse("UI.SOUND.UNSAVED", "Save the map first, so the sound can be copied beside it."));
    }
    const std::string name = requested_name.empty() ? echo::path_utf8(wav.stem()) : std::string(requested_name);
    if (const std::string busy = sound_events_unavailable(); !busy.empty()) return diagnostics_of(refuse("UI.AUDIO.EVENTS_MISSING", busy));
    CustomSoundSet& set = session_.custom_sounds();
    if (const std::string problem = custom_sound_name_problem(name, *sound_events(), set); !problem.empty()) {
        return diagnostics_of(refuse("UI.SOUND.NAME", problem));
    }

    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(wav);
    if (!bytes.has_value()) return diagnostics_of(refuse("UI.SOUND.READ", "The file " + echo::path_utf8(wav) + " cannot be read."));
    Result<ww::Pcm> pcm = ww::read_wav(bytes.value());
    if (!pcm.has_value()) {
        return diagnostics_of(refuse("UI.SOUND.WAV", echo::path_utf8(wav.filename()) + " cannot be imported: " + first_diagnostic(pcm.diagnostics())));
    }
    const ww::Pcm& audio = pcm.value();
    const f32 seconds = audio.channels == 0 || audio.sample_rate == 0
                            ? 0.f
                            : static_cast<f32>(audio.samples.size() / audio.channels) / static_cast<f32>(audio.sample_rate);
    if (seconds > kMaxCustomSoundSeconds) {
        return diagnostics_of(refuse("UI.SOUND.TOO_LONG", echo::path_utf8(wav.filename()) + " is " + std::to_string(static_cast<int>(seconds + 0.5f))
                                                              + " s long; a project sound can be at most 60 s."));
    }

    std::shared_ptr<const std::vector<u32>> stock = stock_wwise_ids(session_.corpus());
    if (stock->empty()) {
        return diagnostics_of(refuse("UI.SOUND.NO_STOCK_IDS",
                                     "The game's sound banks could not be read, so a new sound's ids cannot be checked against theirs."));
    }
    std::optional<Diagnostic> quest_ids_unread;
    if (!quest_data.empty() && !perf::mutant("import-ignores-quest-ids")) {
        std::string why;
        if (const auto quest = quest::quest_wwise_ids(quest_id_paths(session_, quest_data), &why)) {
            stock = std::make_shared<const std::vector<u32>>(quest::union_wwise_ids(*stock, *quest));
        } else {
            quest_ids_unread = Diagnostic{Severity::Warning, "UI.SOUND.QUEST_IDS",
                                          "The Quest game's sound ids could not be read (" + why + "); the Quest export checks them again.", name, {}};
        }
    }
    const std::string map = session_.export_map_name();
    std::string bank_seed = set.bank_seed;
    if (bank_seed.empty()) bank_seed = choose_custom_bank_seed(map, *stock);
    if (bank_seed.empty()) {
        return diagnostics_of(refuse("UI.SOUND.BANK_ID", "Every bank name this map may use for its sounds clashes with a game bank's id."));
    }
    std::vector<u32> taken = custom_sound_ids_taken(set);
    taken.push_back(ww::wwise_id(bank_seed));
    const CustomSoundIds ids = choose_custom_sound_ids(map, name, *stock, taken);

    const fs::path dir = session_.project_path().parent_path();
    const auto numbered = [&](const std::string& stem) { return free_file_for(dir / "sounds" / path_from_utf8(stem + ".wav"), bytes.value()); };
    std::error_code ec;
    const auto is_picked = [&](const fs::path& file) { return fs::equivalent(wav, file, ec); };
    fs::path copy;
    if (const auto deleted = std::ranges::find_if(custom_wavs_to_delete_, is_picked); deleted != custom_wavs_to_delete_.end()) {
        copy = *deleted;   // a deleted sound's own copy, taken back before the save removes it
    } else {
        // Another map in the folder may have a sound of that name.
        copy = numbered(name);
        // The picked file stays the user's: deleting the sound removes the project's copy.
        for (int n = 2; is_picked(copy); ++n) copy = numbered(name + "_" + std::to_string(n));
    }
    const std::string file = generic_path_utf8(copy.lexically_relative(dir));
    if (!fs::exists(copy, ec)) {
        fs::create_directories(copy.parent_path(), ec);
        if (!fs::copy_file(wav, copy, ec)) {
            return diagnostics_of(refuse("UI.SOUND.COPY", "The sound could not be copied to " + echo::path_utf8(copy) + ": " + ec.message()));
        }
    }
    std::erase(custom_wavs_to_delete_, copy);

    if (set.sounds.empty()) {
        set.bank_seed = bank_seed;
        set.bank_id = ww::wwise_id(bank_seed);
        set.bank_name = data_name_key(bank_seed);
    }
    set.project_dir = dir;
    CustomSound sound;
    sound.name = name;
    sound.file = file;
    sound.ids = ids;
    set.sounds.insert(std::ranges::upper_bound(set.sounds, sound.name, {}, &CustomSound::name), std::move(sound));
    session_.custom_sounds_changed();
    install_custom_sound_events(custom_sound_events(set));
    Result<const CustomSound*> imported(set.find(name));
    if (quest_ids_unread) imported.add(std::move(*quest_ids_unread));
    return imported;
}

Result<SoundIdRegen> EditorController::regenerate_custom_sound_ids(std::optional<std::string> name, const std::filesystem::path& quest_data) {
    namespace ww = codecs::wwise;
    if (edit_locked()) return diagnostics_of(refuse_locked());
    if (!session_.is_open()) return diagnostics_of(refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing."));
    const CustomSoundSet& set = session_.custom_sounds();
    if (name && set.find(*name) == nullptr) {
        return diagnostics_of(refuse("UI.SOUND.UNKNOWN", "This project has no sound named '" + *name + "'."));
    }
    if (quest_data.empty()) {
        return diagnostics_of(refuse("UI.SOUND.NO_QUEST_DATA", "Choose the Quest data folder first; the ids are already clear of the PC game's."));
    }
    const std::shared_ptr<const std::vector<u32>> pc = stock_wwise_ids(session_.corpus());
    if (pc->empty()) {
        return diagnostics_of(refuse("UI.SOUND.NO_STOCK_IDS", "The game's sound banks could not be read, so the sounds' ids cannot be checked against theirs."));
    }
    std::string why;
    const std::shared_ptr<const std::vector<u32>> quest = quest::quest_wwise_ids(quest_id_paths(session_, quest_data), &why);
    if (!quest) {
        return diagnostics_of(refuse("UI.SOUND.QUEST_IDS", "The Quest game's sound ids could not be read (" + why + "), so the sounds' clashes cannot be found."));
    }
    const std::vector<u32> stock = quest::union_wwise_ids(*pc, *quest);

    SoundIdRegen out;
    const CustomBankIds bank_before{set.bank_seed, set.bank_id, set.bank_name};
    CustomBankIds       bank_after = bank_before;
    if (!set.sounds.empty() && std::ranges::binary_search(stock, set.bank_id)) {
        const std::string seed = rechoose_custom_bank_seed(set.bank_seed, stock, custom_sound_ids_taken(set));
        if (seed.empty()) {
            return diagnostics_of(refuse("UI.SOUND.BANK_ID", "Every bank name this map may use for its sounds clashes with a PC or Quest game bank's id."));
        }
        bank_after = {seed, ww::wwise_id(seed), data_name_key(seed)};
        out.changes.push_back({set.bank_seed, "bank", bank_before.id, bank_after.id});
    }

    const std::string map = session_.export_map_name();
    std::vector<CustomSound> current = set.sounds;   // earlier re-picks join `taken` for the later sounds
    NamedSoundIds before, after;
    std::unordered_map<u32, u32> events;
    std::unordered_map<u32, std::string> sound_of_event;
    for (CustomSound& sound : current) {
        if (name && sound.name != *name) continue;
        std::vector<u32> taken;
        for (const CustomSound& other : current) {
            if (&other == &sound) continue;
            taken.insert(taken.end(), {other.ids.sound, other.ids.media, other.ids.event, other.ids.action, other.ids.attenuation});
        }
        taken.push_back(bank_after.id);
        const CustomSoundIds next = rechoose_custom_sound_ids(sound.ids, map, sound.name, stock, taken);
        if (next == sound.ids) continue;
        add_id_changes(out.changes, sound.name, sound.ids, next);
        before.emplace_back(sound.name, sound.ids);
        after.emplace_back(sound.name, next);
        if (next.event != sound.ids.event) {
            events.emplace(sound.ids.event, next.event);
            sound_of_event.emplace(sound.ids.event, sound.name);
        }
        sound.ids = next;
    }
    if (out.changes.empty()) return out;

    const std::string label = name ? "Regenerate the sound ids of '" + *name + "'" : std::string("Regenerate sound ids");
    const auto refused = [&](const std::string& what) { return diagnostics_of(refuse("UI.SOUND.REGEN_REFERENCES", what + "; nothing was changed.")); };
    const auto new_bits = [&](u64 bits) -> std::optional<u64> {
        const auto to = events.find(static_cast<u32>(bits));
        if (to == events.end()) return std::nullopt;
        return (bits & ~u64{0xFFFFFFFFu}) | to->second;
    };

    struct HeldRow {
        const model::Actor*             actor{};
        const model::ComponentInstance* row{};
        bool                            ambient{}, script{};
    };
    std::vector<HeldRow> rows;   // one replacement per component, so no two parts edit the same row
    std::map<std::string, std::vector<u32>> graph_events;
    const model::Document& doc = document();
    const NameTable& names = session_.names();
    if (!events.empty() && !perf::mutant("regen-skips-remap")) {
        for_each_sound_holder(doc, session_.graphs().get(), [&](const SoundHolder& h) {
            if (!new_bits(h.bits)) return;
            const u32 event = static_cast<u32>(h.bits);
            if (h.kind == SoundHolderKind::GraphLiteral || h.kind == SoundHolderKind::GraphVariable) {
                std::vector<u32>& held = graph_events[std::string(h.graph)];
                if (std::ranges::find(held, event) == held.end()) held.push_back(event);
                return;
            }
            if (rows.empty() || rows.back().row != h.component) rows.push_back({h.actor, h.component});
            const bool ambient = h.kind == SoundHolderKind::AmbientEvent;
            (ambient ? rows.back().ambient : rows.back().script) = true;
            out.references.push_back({(ambient ? "the ambient sound '" : "a script sound setting of '") + actor_label(*h.actor, names) + "'",
                                      sound_of_event[event], event, events.at(event)});
        });
    }

    std::vector<persist::AuthoredCommand> parts;
    parts.push_back({std::make_unique<CustomSoundIdsCommand>(session_, std::move(before), std::move(after), bank_before, bank_after, label),
                     persist::JournaledCommand{std::string(kSoundIdsKind), {}}});
    for (const HeldRow& held : rows) {
        model::ComponentInstance next = *held.row;
        const std::string object = "'" + actor_label(*held.actor, names) + "'";
        if (held.ambient) {
            const std::optional<AmbientSoundFields> fields = ambient_sound_fields(next);
            std::optional<model::ComponentInstance> moved;
            if (fields) moved = with_ambient_sound_fields(next, {static_cast<u32>(*new_bits(fields->event)), fields->audible_distance});
            if (!moved) return refused("The ambient sound " + object + " cannot be updated");
            next = std::move(*moved);
        }
        if (held.script) {
            Result<model::NestedTable> table = model::read_nested(next, "soundsymdata");
            if (!table.has_value()) return refused("The script sound settings of " + object + " cannot be read");
            for (model::NestedRow& row : table.value().rows) {
                for (auto& [leaf, value] : row.leaves) {
                    u64* bits = leaf == "value" ? std::get_if<u64>(&value.v) : nullptr;
                    if (bits == nullptr) continue;
                    if (const std::optional<u64> moved = new_bits(*bits)) *bits = *moved;
                }
            }
            Result<model::ComponentInstance> written = model::write_nested(next, table.value());
            if (!written.has_value()) return refused("The script sound settings of " + object + " cannot be written");
            next = std::move(written.value());
        }
        Result<persist::AuthoredCommand> replaced = persist::author_replace_component(doc, held.actor->id, std::move(next), label);
        if (!replaced.has_value()) return refused("The sounds of " + object + " cannot be updated (" + first_diagnostic(replaced.diagnostics()) + ")");
        parts.push_back(std::move(replaced.value()));
    }

    if (!graph_events.empty() && !perf::mutant("regen-skips-graph")) {
        std::string no_catalog;
        const script::NodeCatalog* catalog = script_catalog(&no_catalog);
        if (catalog == nullptr) return refused("The scripts cannot be updated: " + no_catalog);
        const std::shared_ptr<script::GraphStore>& store = session_.graphs();
        for (const auto& [graph, held] : graph_events) {
            const std::shared_ptr<const script::AuthoredGraph> was = store->get(graph);
            if (!was) return refused("The script '" + graph + "' cannot be read");
            std::size_t  renamed = 0;
            script::Edit edit = script::rename_sound_references(*was, *catalog, events, renamed);
            if (!edit.graph) return refused("The script '" + graph + "' cannot be updated (" + edit.refusal + ")");
            if (renamed == 0) continue;
            if (perf::mutant("regen-skips-variables")) edit.graph->variables = was->variables;
            parts.push_back({std::make_unique<script::GraphEditCommand>(store, graph, was, std::make_shared<const script::AuthoredGraph>(std::move(*edit.graph)), label),
                             persist::JournaledCommand{std::string(kGraphEditKind), {}}});
            for (const u32 event : held) out.references.push_back({"the script '" + graph + "'", sound_of_event[event], event, events.at(event)});
        }
    }

    if (perf::mutant("regen-two-undo-steps") && parts.size() > 1) {
        std::vector<persist::AuthoredCommand> ids_only;
        ids_only.push_back(std::move(parts.front()));
        parts.erase(parts.begin());
        Result<persist::AuthoredCommand> first = persist::author_compound(std::move(ids_only), label);
        if (!first.has_value()) return diagnostics_of(first);
        if (Status s = submit_command(std::move(first.value()), label); !s.ok()) return diagnostics_of(s);
    }
    Result<persist::AuthoredCommand> compound = persist::author_compound(std::move(parts), label);
    if (!compound.has_value()) return diagnostics_of(compound);
    if (Status s = submit_command(std::move(compound.value()), label); !s.ok()) return diagnostics_of(s);
    return out;
}

Result<bool> EditorController::set_custom_sound(std::string_view name, std::optional<f32> volume_db, std::optional<bool> positional_3d,
                                                std::optional<f32> max_distance_m, std::optional<bool> loop) {
    if (edit_locked()) return diagnostics_of(refuse_locked());
    CustomSoundSet& set = session_.custom_sounds();
    const auto it = std::ranges::find(set.sounds, name, &CustomSound::name);
    if (it == set.sounds.end()) return diagnostics_of(refuse("UI.SOUND.UNKNOWN", "This project has no sound named '" + std::string(name) + "'."));
    if (volume_db && !(*volume_db >= -48.f && *volume_db <= 12.f)) {
        return diagnostics_of(refuse("UI.SOUND.VOLUME", "A sound's volume is -48 to +12 dB."));
    }
    if (max_distance_m && !(*max_distance_m >= 1.f && *max_distance_m <= 500.f)) {
        return diagnostics_of(refuse("UI.SOUND.DISTANCE", "A sound's max distance is 1 to 500 m."));
    }
    CustomSound edited = *it;
    if (volume_db) edited.volume_db = *volume_db;
    if (positional_3d) edited.positional_3d = *positional_3d;
    if (max_distance_m) edited.max_distance_m = *max_distance_m;
    if (loop) edited.loop = *loop;
    if (edited == *it) return false;
    *it = std::move(edited);
    session_.custom_sounds_changed();
    install_custom_sound_events(custom_sound_events(set));
    return true;
}

Result<bool> EditorController::delete_custom_sound(std::string_view name) {
    if (edit_locked()) return diagnostics_of(refuse_locked());
    CustomSoundSet& set = session_.custom_sounds();
    const auto it = std::ranges::find(set.sounds, name, &CustomSound::name);
    if (it == set.sounds.end()) return diagnostics_of(refuse("UI.SOUND.UNKNOWN", "This project has no sound named '" + std::string(name) + "'."));
    custom_wavs_to_delete_.push_back(set.wav_path(*it));
    set.sounds.erase(it);
    if (set.sounds.empty()) {
        set.bank_seed.clear();
        set.bank_id = 0;
        set.bank_name = 0;
    }
    session_.custom_sounds_changed();
    install_custom_sound_events(custom_sound_events(set));
    return true;
}

namespace {

// Every value and text a project's own scripts hold, as the names they may be of a model, material or picture.
std::vector<u64> names_in_graphs(const script::GraphStore* graphs) {
    std::vector<u64> names;
    if (graphs == nullptr) return names;
    const auto text = [&](const std::string& t) {
        if (!t.empty()) names.push_back(static_cast<u64>(rad_hash(t)));
    };
    const auto bytes = [&](std::span<const u8> data) {
        for (std::size_t at = 0; at + sizeof(u64) <= data.size(); ++at) {
            u64 v;
            std::memcpy(&v, data.data() + at, sizeof v);
            names.push_back(v);
        }
    };
    for (const std::string& name : graphs->names()) {
        const std::shared_ptr<const script::AuthoredGraph> g = graphs->get(name);
        if (g == nullptr) continue;
        for (const script::GraphNode& n : g->nodes) {
            for (const auto& [port, literal] : n.literals) {
                names.push_back(literal.bits);
                text(literal.text);
            }
        }
        for (const script::GraphVariable& v : g->variables) {
            if (v.initial) names.push_back(*v.initial);
            if (v.initial_text) text(*v.initial_text);
        }
        for (const script::TargetSet& set : g->target_sets) {
            for (const script::ObjectRow& row : set.rows) names.push_back(row.material);
        }
        for (const auto& [key, pool] : g->literal_pool) bytes(pool);
    }
    return names;
}

}  // namespace

Status EditorController::remove_unused_imports() {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::vector<ResourceId> unused = importers::unplaced_import_resources(document(), names_in_graphs(session_.graphs().get()));
    if (unused.empty()) return refuse("UI.ASSETS.NONE_UNUSED", "Every imported model is placed, so nothing is unused.");
    std::vector<persist::ResourceChange> changes;
    for (ResourceId id : unused) changes.push_back({id, std::nullopt});
    return apply_authored(persist::author_resource_set(document(), changes, "Remove unused assets"), "remove unused");
}

namespace {

// An import record is not part of the Document, so it leaves and comes back with its resources' command.
class ImportRecordStep final : public model::Command {
public:
    ImportRecordStep(std::unique_ptr<model::Command> inner, ImportSources& records, ImportSource record, std::size_t at)
        : inner_(std::move(inner)), records_(records), record_(std::move(record)), at_(at) {}
    void apply(model::DocumentEditor& e) override {
        inner_->apply(e);
        std::erase_if(records_, [&](const ImportSource& s) { return s.name == record_.name; });
    }
    void revert(model::DocumentEditor& e) override {
        inner_->revert(e);
        if (std::ranges::find(records_, record_.name, &ImportSource::name) != records_.end()) return;
        records_.insert(records_.begin() + static_cast<std::ptrdiff_t>(std::min(at_, records_.size())), record_);
    }
    std::string label() const override { return inner_->label(); }
    CommandId   coalesce_key() const override { return inner_->coalesce_key(); }
    std::size_t approx_bytes() const override { return inner_->approx_bytes() + sizeof record_ + record_.meshes.size() * sizeof(u64); }

private:
    std::unique_ptr<model::Command> inner_;
    ImportSources&                  records_;
    ImportSource                    record_;
    std::size_t                     at_;
};

}  // namespace

// Only a subset of unplaced_import_resources goes: this record's meshes, then the materials no remaining mesh draws
// with, then the textures no remaining material binds, so another unplaced import sharing a material keeps it.
Status EditorController::remove_import(std::string_view name) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const auto record = std::ranges::find(import_sources_, name, &ImportSource::name);
    if (record == import_sources_.end()) return refuse("IMP.REMOVE.NO_RECORD", "No imported model is called \"" + std::string(name) + "\".");
    if (perf::mutant("import_removal_refuse")) return refuse("IMP.REMOVE.NOT_AVAILABLE", "Removing an import is not available yet.");
    std::unordered_set<u32> unplaced;
    for (const ResourceId id : importers::unplaced_import_resources(document(), names_in_graphs(session_.graphs().get()))) unplaced.insert(static_cast<u32>(id));
    std::unordered_set<u32> gone;
    for (const model::Resource& r : document().resources) {
        if (r.kind == model::ResourceKind::Mesh && unplaced.contains(static_cast<u32>(r.id))
            && std::ranges::find(record->meshes, static_cast<u64>(r.name)) != record->meshes.end()) {
            gone.insert(static_cast<u32>(r.id));
        }
    }
    const bool still_there = std::ranges::any_of(document().resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Mesh && std::ranges::find(record->meshes, static_cast<u64>(r.name)) != record->meshes.end();
    });
    if (gone.empty() && still_there)
        return refuse("IMP.REMOVE.IN_USE", "\"" + std::string(name) + "\" is still used: by an object, a script, or as another model on Quest. Change that first.");
    if (gone.empty()) return refuse("IMP.REMOVE.NOTHING_LEFT", "\"" + std::string(name) + "\" has no model left in this project to remove.");
    const std::size_t parts = gone.size();
    const auto still_used = [&](model::ResourceKind kind, auto&& refs_of) {
        std::unordered_set<u32> used;
        for (const model::Resource& r : document().resources) {
            if (r.kind == kind && !gone.contains(static_cast<u32>(r.id))) refs_of(r, used);
        }
        return used;
    };
    const auto mesh_materials = [](const model::Resource& r, std::unordered_set<u32>& out) {
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body)) {
            for (const model::MeshSubmesh& sm : mesh->submeshes) out.insert(static_cast<u32>(sm.material));
        }
    };
    const auto material_textures = [](const model::Resource& r, std::unordered_set<u32>& out) {
        if (const auto* material = std::get_if<model::MaterialBody>(&r.body)) {
            for (const auto& binding : material->bindings) out.insert(static_cast<u32>(binding.texture));
        }
    };
    const auto take_unshared = [&](model::ResourceKind owner_kind, auto&& refs_of, model::ResourceKind kind) {
        const std::unordered_set<u32> kept = still_used(owner_kind, refs_of);
        std::unordered_set<u32> taken;
        for (const model::Resource& r : document().resources) {
            if (r.kind == owner_kind && gone.contains(static_cast<u32>(r.id))) refs_of(r, taken);
        }
        for (const model::Resource& r : document().resources) {
            const u32 id = static_cast<u32>(r.id);
            if (r.kind == kind && taken.contains(id) && unplaced.contains(id) && !kept.contains(id)) gone.insert(id);
        }
    };
    take_unshared(model::ResourceKind::Mesh, mesh_materials, model::ResourceKind::Material);
    take_unshared(model::ResourceKind::Material, material_textures, model::ResourceKind::Texture);

    std::vector<persist::ResourceChange> changes;
    for (const model::Resource& r : document().resources) {
        if (gone.contains(static_cast<u32>(r.id))) changes.push_back({r.id, std::nullopt});
    }
    const std::string shown(name);
    Result<persist::AuthoredCommand> authored = persist::author_resource_set(document(), changes, "Remove " + shown);
    if (authored.has_value()) {
        const auto at = static_cast<std::size_t>(record - import_sources_.begin());
        authored.value().command = std::make_unique<ImportRecordStep>(std::move(authored.value().command), import_sources_, *record, at);
    }
    Status status = apply_authored(std::move(authored), "import removal");
    if (status.ok()) {
        status.add({Severity::Info, "IMP.REMOVE.DONE",
                    "Removed the imported model \"" + shown + "\" (" + std::to_string(parts) + (parts == 1 ? " part" : " parts")
                        + " and the materials and textures only it used). Undo brings it back.",
                    shown, {}});
    }
    return status;
}

void EditorController::restamp_import_source(std::string_view name, const SourceStamp& stamp) {
    for (ImportSource& s : import_sources_) {
        if (s.name == name) s.origin.stamp = stamp;
    }
}

// Like restamp_import_source, this marks nothing unsaved: the session has no project-dirty setter this file can reach.
void EditorController::set_import_auto_reimport(std::string_view name, bool on) {
    for (ImportSource& s : import_sources_) {
        if (s.name == name) s.auto_reimport = on;
    }
}

namespace {

bool same_value(const model::FieldValue& a, const model::FieldValue& b) {
    if (a.kind != b.kind || a.v.index() != b.v.index()) return false;
    return std::visit([&b](const auto& x) {
        using T = std::decay_t<decltype(x)>;
        const T& y = std::get<T>(b.v);
        if constexpr (std::is_same_v<T, std::vector<u8>>) {
            return x == y;
        } else {
            return std::memcmp(&x, &y, sizeof x) == 0;
        }
    }, a.v);
}

const model::ComponentInstance* find_component(std::span<const model::ComponentInstance> comps, const model::ComponentInstance& like) {
    for (const model::ComponentInstance& c : comps) {
        if (c.system == like.system && c.instance_name == like.instance_name) return &c;
    }
    return nullptr;
}

const model::FieldValue* find_field(const model::ComponentInstance& comp, FieldId id) {
    for (const auto& [field, value] : comp.fields) {
        if (field == id) return &value;
    }
    return nullptr;
}

Aabb bounds_of(const model::MeshBody& mesh) {
    Aabb box{mesh.positions.empty() ? Vec3{} : mesh.positions.front(), mesh.positions.empty() ? Vec3{} : mesh.positions.front()};
    for (const Vec3& p : mesh.positions) {
        box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
        box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
    }
    return box;
}

bool same_body(const model::MaterialBody& a, const model::MaterialBody& b) {
    const auto same_bindings = [](const model::TextureBinding& x, const model::TextureBinding& y) {
        return x.input_name == y.input_name && x.texture == y.texture;
    };
    return a.blendmode == b.blendmode && a.mattype == b.mattype && a.flags == b.flags && std::memcmp(&a.bakecolor, &b.bakecolor, sizeof a.bakecolor) == 0
           && a.shaderset == b.shaderset && std::ranges::equal(a.bindings, b.bindings, same_bindings) && a.scalar_params == b.scalar_params
           && a.params == b.params && a.stock_textures == b.stock_textures && a.label == b.label && a.user_edited == b.user_edited && a.look == b.look;
}

u64 key_of(const model::MeshBody& b, std::size_t at, bool reversed = false) {
    const Vec3& p0 = b.positions[b.indices[at]];
    const Vec3& p1 = b.positions[b.indices[at + 1]];
    const Vec3& p2 = b.positions[b.indices[at + 2]];
    return reversed ? triangle_key(p0, p2, p1) : triangle_key(p0, p1, p2);
}

struct FacesApplied {
    std::vector<u32>          source_of;   // per submesh added past the file's: the submesh its faces came from
    std::vector<FaceOverride> kept;        // the overrides that still apply
    std::vector<u64>          gone;        // materials some of whose faces the file no longer has
    bool                      unwrap_failed{};
};

// Re-applies a part's face overrides to the file's body by triangle key (MATERIALS §5.8 step 3). An override the old
// body no longer shows (undone since it was recorded) is dropped; a back face the file already has is not doubled (N7).
FacesApplied reapply_faces(model::MeshBody& next, const model::MeshBody& old, const model::Document& doc, u32 part,
                           std::span<const FaceOverride> faces, const std::function<ResourceId(u64)>& id_of) {
    FacesApplied out;
    if (std::ranges::none_of(faces, [&](const FaceOverride& f) { return f.part == part; })) return out;
    std::unordered_map<u64, u64> old_material;   // triangle key -> the Material resource its submesh draws
    for (const model::MeshSubmesh& s : old.submeshes) {
        const model::Resource* m = model::find_resource(doc, s.material);
        for (u32 t = 0; t + 2 < s.index_count; t += 3) old_material.try_emplace(key_of(old, std::size_t{s.first_index} + t), m ? static_cast<u64>(m->name) : 0);
    }
    struct Tri { u32 submesh{}; std::size_t at{}; };
    std::unordered_map<u64, Tri> front, reversed;
    for (u32 k = 0; k < next.submeshes.size(); ++k) {
        const model::MeshSubmesh& s = next.submeshes[k];
        for (u32 t = 0; t + 2 < s.index_count; t += 3) {
            const std::size_t at = std::size_t{s.first_index} + t;
            front.try_emplace(key_of(next, at), Tri{k, at});
            reversed.try_emplace(key_of(next, at, true), Tri{k, at});
        }
    }
    std::vector<u8> moved(next.indices.size() / 3, 0);
    std::vector<std::vector<u32>> back_of(next.submeshes.size());
    std::vector<std::pair<u64, u32>> groups;   // (material, source submesh)
    std::vector<std::vector<u32>>    group_indices;
    const std::size_t file_vertices = next.positions.size();
    constexpr u32 kUnmapped = ~u32{0};
    std::vector<u32> twin(file_vertices, kUnmapped);
    const auto twin_of = [&](u32 v) {
        if (twin[v] != kUnmapped) return twin[v];
        twin[v] = static_cast<u32>(next.positions.size());
        next.positions.push_back(next.positions[v]);
        if (v < next.normals.size()) next.normals.push_back({-next.normals[v].x, -next.normals[v].y, -next.normals[v].z});
        if (v < next.tangents.size()) next.tangents.push_back({-next.tangents[v].x, -next.tangents[v].y, -next.tangents[v].z, next.tangents[v].w});
        if (v < next.uv0.size()) next.uv0.push_back(next.uv0[v]);
        if (v < next.uv1_lightmap.size()) next.uv1_lightmap.push_back(next.uv1_lightmap[v]);
        if (v < next.colors_rgba8.size()) next.colors_rgba8.push_back(next.colors_rgba8[v]);
        return twin[v];
    };
    const auto lost = [&](u64 material) {
        if (std::ranges::find(out.gone, material) == out.gone.end()) out.gone.push_back(material);
    };
    for (const FaceOverride& f : faces) {
        if (f.part != part) continue;
        const auto was = old_material.find(f.triangle_key);
        if (was == old_material.end() || (!f.back_face && was->second != f.material)) continue;
        if (f.back_face) {
            if (front.contains(f.triangle_key)) {
                out.kept.push_back(f);
                continue;
            }
            const auto tri = reversed.find(f.triangle_key);
            if (tri == reversed.end()) {
                lost(was->second);
                continue;
            }
            const u32 a = next.indices[tri->second.at], b = next.indices[tri->second.at + 1], d = next.indices[tri->second.at + 2];
            back_of[tri->second.submesh].insert(back_of[tri->second.submesh].end(), {twin_of(a), twin_of(d), twin_of(b)});
            out.kept.push_back(f);
            continue;
        }
        const auto tri = front.find(f.triangle_key);
        if (tri == front.end()) {
            lost(f.material);
            continue;
        }
        if (moved[tri->second.at / 3] != 0) continue;
        moved[tri->second.at / 3] = 1;
        const std::pair<u64, u32> group{f.material, tri->second.submesh};
        auto g = std::ranges::find(groups, group);
        if (g == groups.end()) {
            groups.push_back(group);
            group_indices.emplace_back();
            g = groups.end() - 1;
        }
        std::vector<u32>& into = group_indices[static_cast<std::size_t>(g - groups.begin())];
        into.insert(into.end(), next.indices.begin() + static_cast<std::ptrdiff_t>(tri->second.at), next.indices.begin() + static_cast<std::ptrdiff_t>(tri->second.at + 3));
        out.kept.push_back(f);
    }
    if (groups.empty() && next.positions.size() == file_vertices) return out;
    std::vector<u32> indices;
    indices.reserve(next.indices.size() + (next.positions.size() - file_vertices) * 3);
    for (u32 k = 0; k < next.submeshes.size(); ++k) {
        model::MeshSubmesh& s = next.submeshes[k];
        const std::size_t first = indices.size();
        for (u32 t = 0; t + 2 < s.index_count; t += 3) {
            const std::size_t at = std::size_t{s.first_index} + t;
            if (moved[at / 3] == 0) indices.insert(indices.end(), next.indices.begin() + static_cast<std::ptrdiff_t>(at), next.indices.begin() + static_cast<std::ptrdiff_t>(at + 3));
        }
        indices.insert(indices.end(), back_of[k].begin(), back_of[k].end());
        s.first_index = static_cast<u32>(first);
        s.index_count = static_cast<u32>(indices.size() - first);
    }
    for (std::size_t g = 0; g < groups.size(); ++g) {
        next.submeshes.push_back({static_cast<u32>(indices.size()), static_cast<u32>(group_indices[g].size()), id_of(groups[g].first)});
        indices.insert(indices.end(), group_indices[g].begin(), group_indices[g].end());
        out.source_of.push_back(groups[g].second);
    }
    next.indices = std::move(indices);
    // Back faces copy their fronts' lightmap UVs, so the unwrap charts the part again, as add_back_faces does.
    if (next.positions.size() != file_vertices) {
        out.unwrap_failed = importers::mesh::ensure_lightmap_uv(next).origin == importers::mesh::LightmapUvOrigin::None;
    }
    return out;
}

// The labels the material panel shows the edited sockets under. "base" has no socket: it is the game material.
std::string edited_socket_labels(const EditorController& c, ResourceId material, std::span<const EditedSocket> edited) {
    const Result<MaterialGraph> graph = material_graph(c, material);
    const auto label_of = [&](const EditedSocket& edit) -> std::string_view {
        if (edit == "base") return "game material";
        if (!graph.has_value()) return {};
        for (const Socket& s : graph.value().sockets) {
            if (edited_socket_of(s) == edit) return s.label;
        }
        return {};
    };
    std::string out;
    std::size_t unlisted = 0;
    for (const EditedSocket& edit : edited) {
        const std::string_view label = label_of(edit);
        if (label.empty()) {
            ++unlisted;
            continue;
        }
        out += (out.empty() ? "" : ", ") + std::string(label);
    }
    if (unlisted == 0) return out;
    const std::string count = unlisted == 1 ? std::string("one") : std::to_string(unlisted);
    const std::string settings = unlisted == 1 ? " setting" : " settings";
    return out.empty() ? count + settings + " it no longer lists" : out + " and " + count + " more" + settings + " it no longer lists";
}

}  // namespace

Status EditorController::reimport_model(std::string_view name, const importers::ImportedModel& file,
                                        const ImportOrigin& origin) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const auto record = std::find_if(import_sources_.begin(), import_sources_.end(),
                                     [&](const ImportSource& s) { return s.name == name; });
    const std::string quoted = "'" + std::string(name) + "'";
    if (record == import_sources_.end()) {
        return refuse("UI.REIMPORT.NO_SOURCE", quoted + " has no recorded source file, so it cannot be re-imported. Import the file as a new model instead.");
    }
    if (!importers::lightmap_uv_ready(file)) {
        return refuse("UI.REIMPORT.UNWRAPPING", "The lightmap UVs of " + quoted + " are still being unwrapped.");
    }
    // Levels of detail (FWR-45): the file's tier-0 parts are the model's parts below; each one's levels rebuild the
    // bands of the near mesh it updates, after the parts.
    const ImportedLayout layout = imported_layout(file);
    std::vector<int> band_near(file.parts.size(), -1);   // a level past tier 0 -> its object's tier-0 file part
    if (std::ranges::any_of(layout.part_lod_tier, [](u32 tier) { return tier > 0; })) {
        if (Status matched = match_lod_parts(layout, file.parts.size(), band_near); !matched.ok()) return matched;
    }
    std::vector<std::size_t> file_part_of;   // tier-0 part -> its file part
    for (std::size_t p = 0; p < file.parts.size(); ++p) {
        if (band_near[p] < 0) file_part_of.push_back(p);
    }
    std::optional<importers::ImportedModel> tier0;
    if (file_part_of.size() != file.parts.size()) {
        tier0.emplace();
        tier0->materials = file.materials;
        tier0->textures = file.textures;
        tier0->lights = file.lights;
        tier0->has_lightmap_uv = file.has_lightmap_uv;
        for (const std::size_t p : file_part_of) {
            tier0->parts.push_back(file.parts[p]);
            tier0->part_bounds.push_back(file.part_bounds[p]);
            tier0->part_submesh_materials.push_back(p < file.part_submesh_materials.size() ? file.part_submesh_materials[p] : std::vector<int>{});
        }
    }
    const importers::ImportedModel& model = tier0 ? *tier0 : file;
    std::unordered_set<u64> record_bands;
    for (const u64 mesh_name : record->meshes) {
        const model::Resource* mesh = resource_named(document(), model::ResourceKind::Mesh, mesh_name);
        const auto* body = mesh != nullptr ? std::get_if<model::MeshBody>(&mesh->body) : nullptr;
        if (body == nullptr) continue;
        for (const model::MeshLodBand& band : body->lod_tiers) {
            if (const model::Resource* b = model::find_resource(document(), band.mesh)) record_bands.insert(static_cast<u64>(b->name));
        }
    }
    if (!record_bands.empty()) bands_last(*record, record_bands);
    const std::size_t near_meshes = record->meshes.size() - static_cast<std::size_t>(std::ranges::count_if(record->meshes, [&](u64 m) { return record_bands.contains(m); }));
    // Part i of the file updates the model's part i. Old parts past the file's keep their geometry; file parts past
    // the model's are left out, since no placement draws them.
    const std::size_t updated_parts = std::min(model.parts.size(), near_meshes);
    const std::vector<u64> names(record->meshes.begin(), record->meshes.begin() + static_cast<std::ptrdiff_t>(updated_parts));
    std::optional<Diagnostic> parts_changed;
    if (model.parts.size() != near_meshes) {
        const std::string counts = "The file now makes " + std::to_string(model.parts.size()) + " part(s) where " + quoted + " has "
                                   + std::to_string(near_meshes);
        if (updated_parts == 0 || perf::mutant("reimport_parts_refuse")) {
            return refuse("UI.REIMPORT.PARTS", counts + ", so its placements cannot carry over. Nothing was changed; import it as a new model instead.");
        }
        parts_changed = Diagnostic{Severity::Warning, "UI.REIMPORT.PARTS",
                                   counts + ". The first " + std::to_string(updated_parts) + " part(s) were updated"
                                       + (model.parts.size() < near_meshes ? "; the rest keep their old geometry."
                                                                                     : "; the file's extra part(s) were left out. Import the file as a new model to place them."),
                                   std::string(name), {}};
    }
    // Each submesh takes the material the file now gives it, found by the file's material name: the file may have
    // moved its materials between faces, added slots or dropped some. A material the file names for the first time
    // is made as an import makes it.
    std::vector<importers::ImportedMaterial> file_materials = model.materials;
    std::vector<std::vector<int>> file_slot(names.size());
    int default_material = -1;
    for (std::size_t i = 0; i < names.size(); ++i) {
        file_slot[i].assign(model.parts[i].submeshes.size(), -1);
        for (std::size_t s = 0; s < file_slot[i].size(); ++s) {
            const int m = i < model.part_submesh_materials.size() && s < model.part_submesh_materials[i].size() ? model.part_submesh_materials[i][s] : -1;
            if (m >= 0 && static_cast<std::size_t>(m) < file_materials.size()) {
                file_slot[i][s] = m;
                continue;
            }
            if (default_material < 0) {
                default_material = static_cast<int>(file_materials.size());
                file_materials.push_back(importers::default_imported_material());
            }
            file_slot[i][s] = default_material;
        }
    }
    std::unordered_map<std::string, u64> made_for;   // the file's material name -> the Material resource made for it
    std::unordered_set<u64> own;                     // every material the import made
    for (const auto& [material, file_name] : record->materials) {
        own.insert(material);
        if (resource_named(document(), model::ResourceKind::Material, material)) made_for.try_emplace(file_name, material);
    }
    std::vector<u64> material_of(file_materials.size(), 0);   // by file material: its resource name
    ImportedMaterials first_seen;
    std::vector<std::size_t> fresh_of;   // first_seen.materials index -> file material index
    for (const std::vector<int>& of_part : file_slot) {
        for (const int m : of_part) {
            const auto fm = static_cast<std::size_t>(m);
            if (material_of[fm] != 0 || std::ranges::find(fresh_of, fm) != fresh_of.end()) continue;
            if (const auto made = made_for.find(file_materials[fm].name); made != made_for.end()) {
                material_of[fm] = made->second;
            } else {
                first_seen.materials.push_back(file_materials[fm]);
                fresh_of.push_back(fm);
            }
        }
    }
    // Values refresh (F6): every material the file still names is rebuilt from the file, then merged per socket with
    // the user's edits. A material whose base or pass the user changed binds onto the family it draws with now (N3).
    Result<std::vector<importers::ShadersetRowUser>> run_users = importers::level_shaderset_row_users(document());
    std::unordered_map<u64, importers::ShadersetRow> drawn_row;   // Material resource -> the row it draws with now
    if (run_users.has_value()) {
        for (const importers::ShadersetRowUser& u : run_users.value()) {
            if (std::ranges::find(names, u.model) == names.end()) continue;
            const model::Resource* mesh = resource_named(document(), model::ResourceKind::Mesh, u.model);
            const auto* body = mesh != nullptr ? std::get_if<model::MeshBody>(&mesh->body) : nullptr;
            if (body == nullptr || u.index >= body->submeshes.size()) continue;
            if (const model::Resource* m = model::find_resource(document(), body->submeshes[u.index].material)) drawn_row.try_emplace(static_cast<u64>(m->name), u.row);
        }
    }
    const std::size_t fresh_count = first_seen.materials.size();
    std::vector<std::optional<importers::ShadersetRow>> keep_family(fresh_count);
    std::vector<u64> refresh_of;   // by refreshed material (first_seen index - fresh_count): its Material resource
    for (std::size_t fm = 0; fm < file_materials.size(); ++fm) {
        const model::Resource* r = material_of[fm] != 0 ? resource_named(document(), model::ResourceKind::Material, material_of[fm]) : nullptr;
        const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
        if (body == nullptr || perf::mutant("reimport_keeps_old_body")) continue;
        const bool rebased = std::ranges::binary_search(body->user_edited, edited_socket("base")) || std::ranges::binary_search(body->user_edited, edited_socket("pass"));
        const auto row = drawn_row.find(material_of[fm]);
        keep_family.push_back(rebased && row != drawn_row.end() && !perf::mutant("refresh_reruns_family") ? std::optional(row->second) : std::nullopt);
        first_seen.materials.push_back(file_materials[fm]);
        refresh_of.push_back(material_of[fm]);
    }
    struct Refreshed { u64 material{}; model::MaterialBody file; std::vector<u64> refs; std::optional<importers::ShadersetRow> row; };
    std::vector<Refreshed> refreshed;
    std::vector<std::pair<u64, std::string>> added_materials;
    if (!first_seen.materials.empty()) {
        first_seen.textures = model.textures;
        ImportMaterialSet made;
        if (Status s = build_import_materials(name, "model/" + record->name, first_seen, model.parts, made, keep_family); !s.ok()) return s;
        std::size_t material_entry = 0;
        std::erase_if(made.entries, [&](const AddImportResources::Entry& e) {
            if (e.kind != model::ResourceKind::Material) return false;
            const std::size_t m = material_entry++;
            if (m < fresh_count) return false;
            refreshed.push_back({refresh_of[m - fresh_count], std::get<model::MaterialBody>(e.body), e.refs, made.family_of[m]});
            return true;
        });
        std::unordered_map<u64, ResourceId> known;
        std::erase_if(made.entries, [&](const AddImportResources::Entry& e) {
            const model::Resource* held = resource_named(document(), e.kind, static_cast<u64>(e.name));
            if (held != nullptr) known.emplace(static_cast<u64>(e.name), held->id);
            return held != nullptr;
        });
        // Added outside the undo step, as an import adds its resources: an undo leaves them unused, never half bound.
        AddImportResources add_resources(std::move(made.entries), std::move(known));
        session_.commands().run_bulk(add_resources, std::chrono::milliseconds(8));
        publish_changes();
        for (std::size_t f = 0; f < fresh_of.size(); ++f) {
            material_of[fresh_of[f]] = made.material_names[f];
            added_materials.emplace_back(made.material_names[f], first_seen.materials[f].name);
        }
    }
    std::unordered_map<u64, std::string> file_name_of(record->materials.begin(), record->materials.end());
    for (const auto& added : added_materials) file_name_of.insert(added);
    std::vector<std::pair<ResourceId, model::MaterialBody>> material_writes;   // FWR-61: written through the material gate
    std::vector<KeptEditsOffer>          kept_offers;
    std::unordered_map<u64, importers::ShadersetRow> new_row;   // a refreshed material the file now binds onto another row
    Status status;
    if (parts_changed) status.add(std::move(*parts_changed));
    for (Refreshed& f : refreshed) {
        for (std::size_t b = 0; b < f.file.bindings.size() && b < f.refs.size(); ++b) {
            const model::Resource* t = resource_named(document(), model::ResourceKind::Texture, f.refs[b]);
            f.file.bindings[b].texture = t != nullptr ? t->id : ResourceId{};
        }
        std::erase_if(f.file.bindings, [](const model::TextureBinding& t) { return t.texture == ResourceId{}; });
        const model::Resource* r = resource_named(document(), model::ResourceKind::Material, f.material);
        const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
        if (body == nullptr) continue;
        // The user's picture stays, and Reset goes back to what the file holds now.
        for (const EditedSocket& socket : body->user_edited) {
            if (body->converted_from || !socket.key() || socket.key()->kind != SocketKeyKind::Tex) continue;
            const Symbol64 input{socket.key()->value};
            const auto given = std::ranges::find(f.file.bindings, input, &model::TextureBinding::input_name);
            const model::Resource* picture = given != f.file.bindings.end() ? model::find_resource(document(), given->texture) : nullptr;
            mated::remember_file_map(*this, f.material, input, picture != nullptr ? static_cast<u64>(picture->name) : 0);
        }
        model::MaterialBody merged = perf::mutant("refresh_ignores_edits") ? f.file : merge_reimported_body(*r, f.file);
        if (const auto row = drawn_row.find(f.material); f.row && row != drawn_row.end() && !(*f.row == row->second)) new_row.emplace(f.material, *f.row);
        if (!body->user_edited.empty()) {
            const auto file_name = file_name_of.find(f.material);
            const std::string label = body->label.value_or(file_name != file_name_of.end() ? file_name->second : std::string("material"));
            std::string kept = edited_socket_labels(*this, r->id, body->user_edited);
            status.add({Severity::Info, "UI.REIMPORT.KEPT_EDITS",
                        "'" + label + "' keeps the values you edited in the editor (" + kept + ") over the file's. Use the file's values in Details takes them.",
                        std::string(name), {}});
            kept_offers.push_back({f.material, f.file, body->user_edited, label, std::move(kept)});
        }
        if (!same_body(merged, *body)) material_writes.emplace_back(r->id, std::move(merged));
    }
    std::unordered_set<std::string> still_named;
    for (const importers::ImportedMaterial& m : file_materials) still_named.insert(m.name);
    std::unordered_set<u64> added_names;
    for (const auto& added : added_materials) added_names.insert(added.first);
    const auto id_of = [&](u64 material) {
        const model::Resource* r = resource_named(document(), model::ResourceKind::Material, material);
        return r != nullptr ? r->id : ResourceId{};
    };

    std::vector<persist::ResourceChange> changes;
    std::vector<u32>                     part_vertices;
    std::vector<FaceOverride>            faces_kept;
    std::vector<const model::MeshBody*>  new_bodies;
    std::vector<Aabb>                    old_bounds;
    std::vector<std::vector<importers::ShadersetRow>> runs(names.size());   // per part; empty: the table holds no run for it
    std::vector<std::vector<u64>> slots(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        const model::Resource* mesh = nullptr;
        for (const model::Resource& r : document().resources) {
            if (r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == names[i]) mesh = &r;
        }
        const auto* old_body = mesh ? std::get_if<model::MeshBody>(&mesh->body) : nullptr;
        if (old_body == nullptr) {
            return refuse("UI.REIMPORT.REMOVED", "A part of " + quoted + " was removed from the project (Remove Unused). Undo that, or import the file again.");
        }
        model::MeshBody next = model.parts[i];
        const std::size_t old_count = old_body->submeshes.size();
        // A slot drawing a material the import did not make holds the user's choice (a swap in the editor). It follows the
        // file material that slot was given, wherever the file now puts it; a record from before slots were kept has
        // only the slot's position to go by.
        // Faces the user gave their own material sit in submeshes past the file's.
        const bool slots_known = i < record->slots.size() && !record->slots[i].empty() && record->slots[i].size() <= old_count;
        std::unordered_map<u64, ResourceId> chosen;   // the file's material resource -> the material the user put in its place
        std::vector<std::optional<importers::ShadersetRow>> old_rows(old_count);
        if (run_users.has_value()) {
            for (const importers::ShadersetRowUser& u : run_users.value()) {
                if (u.model == names[i] && u.index < old_count) old_rows[u.index] = u.row;
            }
        }
        std::unordered_map<u64, importers::ShadersetRow> row_for;   // the file's material resource -> the row its old slot drew with
        for (std::size_t s = 0; s < old_count; ++s) {
            const model::Resource* held = model::find_resource(document(), old_body->submeshes[s].material);
            const u64 held_name = held != nullptr ? static_cast<u64>(held->name) : 0;
            const u64 given = slots_known ? (s < record->slots[i].size() ? record->slots[i][s] : 0) : (own.contains(held_name) ? held_name : 0);
            if (given != 0 && old_rows[s]) row_for.try_emplace(given, *old_rows[s]);
            if (given != 0 && held != nullptr && !own.contains(held_name)) chosen.try_emplace(given, held->id);
        }
        if (slots_known && !perf::mutant("reimport_no_rename_carry")) {
            // Rename carry (S6): exactly one file material vanished from this part and exactly one appeared, on the same
            // faces, so the user's choice in its place moves to the new name.
            std::set<u64> vanished, appeared;
            for (const u64 g : record->slots[i]) {
                const auto file_name = file_name_of.find(g);
                if (g != 0 && file_name != file_name_of.end() && !still_named.contains(file_name->second)) vanished.insert(g);
            }
            std::vector<u64> now_given(next.submeshes.size());
            for (std::size_t s = 0; s < now_given.size(); ++s) {
                now_given[s] = material_of[static_cast<std::size_t>(file_slot[i][s])];
                if (added_names.contains(now_given[s])) appeared.insert(now_given[s]);
            }
            if (vanished.size() == 1 && appeared.size() == 1 && chosen.contains(*vanished.begin()) && !chosen.contains(*appeared.begin())) {
                const u64 was = *vanished.begin(), now = *appeared.begin();
                bool same_faces = true;
                for (std::size_t s = 0; s < std::max(record->slots[i].size(), now_given.size()); ++s) {
                    same_faces &= (s < record->slots[i].size() && record->slots[i][s] == was) == (s < now_given.size() && now_given[s] == now);
                }
                if (same_faces) {
                    chosen.emplace(now, chosen.at(was));
                    chosen.erase(was);
                    if (const auto row = row_for.find(was); row != row_for.end()) row_for.try_emplace(now, row->second);
                    status.add({Severity::Info, "UI.REIMPORT.RENAMED",
                                "The file renamed '" + file_name_of[was] + "' to '" + file_name_of[now] + "' on the same faces of part " + std::to_string(i + 1)
                                    + " of " + quoted + ", so the material you chose in its place stays on them.",
                                std::string(name), {}});
                }
            }
        }
        std::unordered_set<u64> chosen_kept;
        slots[i].resize(next.submeshes.size());
        for (std::size_t s = 0; s < next.submeshes.size(); ++s) {
            const u64 given = material_of[static_cast<std::size_t>(file_slot[i][s])];
            slots[i][s] = given;
            ResourceId material = id_of(given);
            if (perf::mutant("reimport_slots_by_position") && s < old_count) material = old_body->submeshes[s].material;
            if (const auto user = chosen.find(given); user != chosen.end()) {
                material = user->second;
                chosen_kept.insert(given);
            } else if (!slots_known && s < old_count) {
                // Without the record of which file material the slot had, a user's choice stays at its position.
                const model::Resource* held = model::find_resource(document(), old_body->submeshes[s].material);
                if (held != nullptr && !own.contains(static_cast<u64>(held->name))) material = held->id;
            }
            next.submeshes[s].material = material;
        }
        for (const auto& [given, user] : chosen) {
            if (chosen_kept.contains(given)) continue;
            const auto file_name = file_name_of.find(given);
            status.add({Severity::Warning, "UI.REIMPORT.SLOT_GONE",
                        "The file no longer gives any face of part " + std::to_string(i + 1) + " of " + quoted + " the material '"
                            + (file_name != file_name_of.end() ? file_name->second : std::string("?"))
                            + "', so the material you chose in its place in the editor is no longer drawn. Drop it on the object again from Library > Materials.",
                        std::string(name), {}});
        }
        const std::size_t file_submeshes = next.submeshes.size();
        const FacesApplied faces = perf::mutant("reimport_drop_face_overrides")
                                       ? FacesApplied{}
                                       : reapply_faces(next, *old_body, document(), static_cast<u32>(i), record->faces, [&](u64 material) {
                                             const model::Resource* custom = resource_named(document(), model::ResourceKind::MaterialEdit, material);
                                             return custom != nullptr ? custom->id : id_of(material);
                                         });
        faces_kept.insert(faces_kept.end(), faces.kept.begin(), faces.kept.end());
        for (const u64 material : faces.gone) {
            const model::Resource* m = resource_named(document(), model::ResourceKind::Material, material);
            const auto* edit = m != nullptr ? std::get_if<model::MaterialEditBody>(&m->body) : nullptr;
            const auto* body = m != nullptr ? std::get_if<model::MaterialBody>(&m->body) : nullptr;
            const std::string label = edit && edit->label ? *edit->label : body && body->label ? *body->label : shown_symbol(material, &document());
            status.add({Severity::Warning, "UI.REIMPORT.FACES_GONE",
                        "Some faces of part " + std::to_string(i + 1) + " of " + quoted + " that you gave '" + label
                            + "' are not in the file any more, so they draw the file's material. The faces still there keep '" + label + "'.",
                        std::string(name), {}});
        }
        if (faces.unwrap_failed) {
            return refuse("UI.FACES.UNWRAP", "The lightmap unwrap could not chart part " + std::to_string(i + 1) + " of " + quoted
                                                 + " with its back faces, so nothing was changed.");
        }
        if (std::ranges::any_of(old_rows, [](const auto& r) { return r.has_value(); })) {
            const importers::ShadersetRow pinned = **std::ranges::find_if(old_rows, [](const auto& r) { return r.has_value(); });
            for (std::size_t s = 0; s < file_submeshes; ++s) {
                const auto moved = new_row.find(slots[i][s]);
                const auto kept = row_for.find(slots[i][s]);
                if (moved != new_row.end() && next.submeshes[s].material == id_of(slots[i][s])) runs[i].push_back(moved->second);
                else runs[i].push_back(kept != row_for.end() ? kept->second : pinned);
            }
            for (const u32 source : faces.source_of) runs[i].push_back(runs[i][source]);
        }
        part_vertices.push_back(static_cast<u32>(next.positions.size()));
        old_bounds.push_back(bounds_of(*old_body));
        changes.push_back({mesh->id, std::move(next)});
    }
    for (const persist::ResourceChange& c : changes) new_bodies.push_back(&std::get<model::MeshBody>(*c.after));
    for (std::size_t i = updated_parts; i < near_meshes; ++i) {
        const model::Resource* kept = resource_named(document(), model::ResourceKind::Mesh, record->meshes[i]);
        if (const auto* body = kept != nullptr ? std::get_if<model::MeshBody>(&kept->body) : nullptr) new_bodies.push_back(body);
    }
    const u64 geometry = geometry_hash(new_bodies);
    new_bodies.clear();   // the material changes below may move `changes`

    // Bands: near mesh i takes its file object's levels in tier order, reusing its old band meshes in order. A band the
    // file no longer has is removed with its record in this same step, since re-import without levels of detail is
    // their remover (K3). A new level gets a new fw_models/<n> mesh, added as an import adds its resources.
    std::vector<std::vector<std::size_t>> file_bands(updated_parts);   // near part -> its levels' file parts, by tier
    for (std::size_t p = 0; p < file.parts.size(); ++p) {
        if (band_near[p] < 0) continue;
        const auto near = static_cast<std::size_t>(std::ranges::find(file_part_of, static_cast<std::size_t>(band_near[p])) - file_part_of.begin());
        if (near < updated_parts) file_bands[near].push_back(p);
    }
    for (std::vector<std::size_t>& bands : file_bands) std::ranges::stable_sort(bands, {}, [&](std::size_t p) { return layout.part_lod_tier[p]; });
    const auto file_materials_of = [&](std::size_t p) {
        return p < file.part_submesh_materials.size() ? std::span<const int>(file.part_submesh_materials[p]) : std::span<const int>{};
    };
    const auto band_body = [&](std::size_t p, const model::MeshBody& near) {
        model::MeshBody body = file.parts[p];
        for (std::size_t s = 0; s < body.submeshes.size(); ++s) {
            const int m = p < file.part_submesh_materials.size() && s < file.part_submesh_materials[p].size() ? file.part_submesh_materials[p][s] : -1;
            const u64 given = m >= 0 && static_cast<std::size_t>(m) < material_of.size() ? material_of[static_cast<std::size_t>(m)] : 0;
            // A material only a level of detail names was not made: the level draws its near submesh's instead.
            const ResourceId made = given != 0 ? id_of(given) : ResourceId{};
            body.submeshes[s].material = made != ResourceId{} ? made
                                         : near.submeshes.empty() ? ResourceId{}
                                                                  : near.submeshes[std::min(s, near.submeshes.size() - 1)].material;
        }
        return body;
    };
    std::vector<std::vector<ResourceId>> old_bands(updated_parts);
    for (std::size_t i = 0; i < updated_parts; ++i) {
        const model::Resource* mesh = resource_named(document(), model::ResourceKind::Mesh, names[i]);
        for (const model::MeshLodBand& band : std::get<model::MeshBody>(mesh->body).lod_tiers) {
            if (model::find_resource(document(), band.mesh) != nullptr) old_bands[i].push_back(band.mesh);
        }
    }
    std::vector<model::FeatureOrigin> band_records_added, band_records_removed;
    std::unordered_set<u64> bands_removed;
    std::vector<u64> bands_added;
    std::vector<std::vector<u64>> new_band_names(updated_parts);
    {
        std::unordered_set<u64> taken;
        for (const model::Resource& r : document().resources) taken.insert(static_cast<u64>(r.name));
        for (const ImportSource& s : import_sources_) taken.insert(s.meshes.begin(), s.meshes.end());
        std::vector<AddImportResources::Entry> entries;
        u32 serial = 0;
        for (std::size_t i = 0; i < updated_parts; ++i) {
            const model::MeshBody& near = std::get<model::MeshBody>(*changes[i].after);
            for (std::size_t t = old_bands[i].size(); t < file_bands[i].size(); ++t) {
                u64 hash = 0;
                do {
                    Result<keys::MapScopedKey> key = keys::map_scoped(session_.settings().level_name, "fw_models/" + std::to_string(++serial));
                    if (!key.has_value()) return Status(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
                    hash = static_cast<u64>(key.value().hash);
                } while (!taken.insert(hash).second);
                AddImportResources::Entry e;
                e.kind = model::ResourceKind::Mesh;
                e.name = static_cast<ResourceNameHash>(hash);
                e.body = band_body(file_bands[i][t], near);
                entries.push_back(std::move(e));
                new_band_names[i].push_back(hash);
                bands_added.push_back(hash);
                band_records_added.push_back(lod_record(hash));
            }
        }
        if (!entries.empty()) {
            // Added outside the undo step, as an import adds its resources: an undo leaves them unused.
            AddImportResources add_resources(std::move(entries));
            session_.commands().run_bulk(add_resources, std::chrono::milliseconds(8));
            publish_changes();
        }
    }
    for (std::size_t i = 0; i < updated_parts; ++i) {
        std::vector<ResourceId> band_ids;
        for (std::size_t t = 0; t < file_bands[i].size(); ++t) {
            if (t < old_bands[i].size()) {
                band_ids.push_back(old_bands[i][t]);
                changes.push_back({old_bands[i][t], band_body(file_bands[i][t], std::get<model::MeshBody>(*changes[i].after))});
            } else {
                const model::Resource* made = resource_named(document(), model::ResourceKind::Mesh, new_band_names[i][t - old_bands[i].size()]);
                if (made == nullptr) return refuse("UI.REIMPORT.FAILED", "A level of detail of " + quoted + " could not be added; nothing was changed.");
                band_ids.push_back(made->id);
            }
        }
        for (std::size_t t = file_bands[i].size(); t < old_bands[i].size(); ++t) {
            const model::Resource* gone = model::find_resource(document(), old_bands[i][t]);
            bands_removed.insert(static_cast<u64>(gone->name));
            band_records_removed.push_back(lod_record(static_cast<u64>(gone->name)));
            changes.push_back({old_bands[i][t], std::nullopt});
        }
        model::MeshBody& near = std::get<model::MeshBody>(*changes[i].after);
        std::vector<u32> band_tiers;
        std::vector<const model::MeshBody*> near_rows;
        std::vector<Vec3> near_points = near.positions;
        for (const std::size_t p : file_bands[i]) {
            band_tiers.push_back(layout.part_lod_tier[p]);
            if (layout.part_lod_tier[p] != 0) continue;
            near_rows.push_back(&file.parts[p]);   // band_body changes only materials, which the stamp leaves out
            near_points.insert(near_points.end(), file.parts[p].positions.begin(), file.parts[p].positions.end());
        }
        const f32 radius = bounding_radius(near_points);
        if (!band_ids.empty() && !(radius > 0.f)) {
            return refuse("UI.REIMPORT.LOD_NO_SIZE", "\"" + std::string(name) + "\" has a part with no size, so its levels of detail "
                                                    "have no distance to switch at; nothing was changed.");
        }
        near.lod_tiers = lod_bands_for(band_tiers, band_ids, radius);
        for (std::size_t k = 0; k < file_bands[i].size() && k < near.lod_tiers.size(); ++k) {
            near.lod_tiers[k].near_submesh = codecs::lod_band_material_follows(
                file_materials_of(i < file_part_of.size() ? file_part_of[i] : file.parts.size()), file_materials_of(file_bands[i][k]));
        }
        const u64 near_hash = codecs::lod_near_hash(near, near_rows);
        for (model::MeshLodBand& band : near.lod_tiers) band.near_hash = near_hash;
    }
    if (perf::mutant("reimport_material_ungated")) {
        for (auto& [material_id, material_body] : material_writes) changes.push_back({material_id, model::ModelFragment{std::move(material_body)}});
        material_writes.clear();
    }

    const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::string label = (origin.blockout ? "Change " : "Reimport ") + std::string(name);
    const std::size_t depth = session_.commands().undo_depth();
    const auto step = [&](Result<persist::AuthoredCommand> authored) {
        if (authored.has_value()) {
            authored.value().command = std::make_unique<GroupedStep>(std::move(authored.value().command), key, label);
        }
        const Status one = apply_authored(std::move(authored), "reimport");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        return one.ok();
    };
    bool ok = step(persist::author_resource_set(document(), changes, label));
    // FWR-61: each refreshed material is written through take_editable and write_material_body, inside this undo entry.
    if (ok && !material_writes.empty()) {
        const Status gated = mated::with_material_key(*this, key, [&]() -> Status {
            Status gate_out;
            for (auto& [material_id, material_body] : material_writes) {
                const Result<EditableMaterial> editable = take_editable(*this, material_id, label);
                if (!editable.has_value()) return Status(std::vector<Diagnostic>(editable.diagnostics().begin(), editable.diagnostics().end()));
                const Status wrote = write_material_body(*this, editable.value(), std::move(material_body), label);
                for (const Diagnostic& d : wrote.diagnostics()) gate_out.add(d);
                if (!wrote.ok()) return gate_out;
                for (const Diagnostic& d : editable.value().notice().diagnostics()) gate_out.add(d);
            }
            return gate_out;
        });
        for (const Diagnostic& d : gated.diagnostics()) status.add(d);
        ok = gated.ok();
    }
    if (ok) {
        if (std::optional<persist::AuthoredCommand> records = persist::author_set_feature_origins(document(), band_records_added, band_records_removed, label)) {
            ok = step(Result<persist::AuthoredCommand>(std::move(*records)));
        }
    }
    for (std::size_t i = 0; ok && i < names.size(); ++i) {
        if (!runs[i].empty()) {
            Result<std::optional<model::BodyPatch>> run = importers::set_model_shaderset_run(document(), names[i], runs[i]);
            for (const Diagnostic& d : run.diagnostics()) status.add(d);
            ok = run.has_value();
            if (ok && run.value()) {
                const model::BodyPatch& patch = *run.value();
                const model::Resource* table = resource_named(document(), patch.kind, static_cast<u64>(patch.name));
                ok = table != nullptr && step(persist::author_set_resource_body(table->id, table->name, patch.after, patch.before, label));
            }
            if (!ok) break;
        }
        const u32 vertices = part_vertices[i];
        Result<std::vector<model::BodyPatch>> rows = importers::resize_model_lightmap_rows(document(), names[i], vertices);
        for (const Diagnostic& d : rows.diagnostics()) status.add(d);
        ok = rows.has_value();
        for (std::size_t p = 0; ok && rows.has_value() && p < rows.value().size(); ++p) {
            model::BodyPatch& patch = rows.value()[p];
            const model::Resource* target = nullptr;
            for (const model::Resource& r : document().resources) {
                if (r.kind == patch.kind && r.name == patch.name) target = &r;
            }
            ok = target != nullptr
                 && step(persist::author_set_resource_body(target->id, target->name, std::move(patch.after), std::move(patch.before), label));
        }
        if (!ok) break;

        // Which template fields carry the bounds: those that differ between two different boxes.
        const auto mesh_name = static_cast<ResourceNameHash>(names[i]);
        Result<std::vector<model::ComponentInstance>> fresh = importers::mesh::static_mesh_components(mesh_name, model.part_bounds[i]);
        Result<std::vector<model::ComponentInstance>> stale = importers::mesh::static_mesh_components(mesh_name, old_bounds[i]);
        for (const auto* r : {&fresh, &stale}) {
            for (const Diagnostic& d : r->diagnostics()) status.add(d);
        }
        ok = fresh.has_value() && stale.has_value();
        if (!ok) break;
        std::vector<std::pair<ActorId, ActorNameHash>> users;
        for (const model::Actor& a : document().actors) {
            if (importers::static_model_of(a) == names[i]) users.push_back({a.id, a.nodeid});
        }
        for (const auto& [actor_id, nodeid] : users) {
            for (const model::ComponentInstance& comp : fresh.value()) {
                const model::ComponentInstance* before = find_component(stale.value(), comp);
                for (const auto& [field, value] : comp.fields) {
                    const model::FieldValue* was = before ? find_field(*before, field) : nullptr;
                    if (was != nullptr && same_value(*was, value)) continue;
                    const model::Actor* actor = model::find_actor(document(), actor_id);
                    const model::ComponentInstance* placed = actor ? find_component(actor->components, comp) : nullptr;
                    const model::FieldValue* current = placed ? find_field(*placed, field) : nullptr;
                    if (current == nullptr || same_value(*current, value)) continue;
                    ok = step(persist::author_set_field(actor_id, nodeid, comp.system, comp.instance_name, field, value, *current, label));
                    if (!ok) break;
                }
                if (!ok) break;
            }
            if (!ok) break;
        }
    }
    if (!ok) {
        // Whole or not at all, as a placement is.
        if (session_.commands().undo_depth() != depth) undo();
        if (status.ok()) status.add({Severity::Blocking, "UI.REIMPORT.FAILED", "Re-importing " + quoted + " failed; nothing was changed.", {}, {}});
        return status;
    }
    record->origin = origin;
    record->geometry = geometry;
    std::erase_if(record->meshes, [&](u64 m) { return bands_removed.contains(m); });
    record->meshes.insert(record->meshes.end(), bands_added.begin(), bands_added.end());
    note_blockout_revision(*record);
    record->materials.insert(record->materials.end(), added_materials.begin(), added_materials.end());
    for (std::size_t i = updated_parts; i < record->slots.size(); ++i) slots.push_back(std::move(record->slots[i]));
    for (const FaceOverride& f : record->faces) {
        if (f.part >= updated_parts) faces_kept.push_back(f);
    }
    record->slots = std::move(slots);
    record->faces = std::move(faces_kept);
    for (KeptEditsOffer& offer : kept_offers) {
        std::erase_if(kept_edits_offers_, [&](const KeptEditsOffer& o) { return o.material == offer.material; });
        kept_edits_offers_.push_back(std::move(offer));
    }
    if (record->placement) record->placement->lights = model.lights;   // a copy placed from now on gets the file's lights as they are
    return status;
}

Status EditorController::locate_import_source(std::string_view name, const std::filesystem::path& file) {
    const auto record = std::ranges::find(import_sources_, name, &ImportSource::name);
    const std::string quoted = "'" + std::string(name) + "'";
    if (record == import_sources_.end()) {
        return refuse("UI.REIMPORT.NO_SOURCE", quoted + " has no recorded source file, so it cannot be re-imported. Import the file as a new model instead.");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) {
        return refuse("UI.REIMPORT.LOCATE", echo::path_utf8(file) + " is not a file, so " + quoted + " still reads from " + echo::path_utf8(record->origin.named_file()) + ".");
    }
    if (!perf::mutant("locate_keeps_old_path")) {
        record->origin.file = file;
        record->origin.not_chosen.clear();
    }
    // source_watch_key: the watcher re-reads the set and arms the located file's folder (C-I3).
    if (!perf::mutant("locate_no_rearm")) ++edit_revision_, ++content_revision_, ++looks_revision_;
    return {};
}

Status EditorController::add_from_palette(PaletteEntryId entry, const Transform& at) {
    if (!ops_.add) return refuse("UI.EDIT.UNAVAILABLE", "Adding from the Library is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::vector<importers::PaletteChild> children;
    if (ops_.palette_children) {
        Result<std::vector<importers::PaletteChild>> found = ops_.palette_children(entry, at);
        if (!found.has_value()) return Status(std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end()));
        children = std::move(found.value());
    }
    std::optional<persist::SourceLevel> source;
    if (ops_.palette_source) {
        Result<persist::SourceLevel> read = ops_.palette_source(entry);
        if (!read.has_value()) return Status(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
        source = std::move(read.value());
    }
    if (children.empty()) {
        std::optional<persist::ActorTemplate> tmpl;
        if (source && ops_.palette_template) {
            Result<persist::ActorTemplate> read = ops_.palette_template(entry);
            if (!read.has_value()) return Status(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
            tmpl = std::move(read.value());
        }
        std::unordered_set<u32> present;
        for (const model::Actor& a : document().actors) present.insert(static_cast<u32>(a.id));
        Result<persist::AuthoredCommand> added = ops_.add(document(), entry, at);
        const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
        std::string label;
        if (tmpl && added.has_value() && added.value().command) {
            label = added.value().command->label();
            added.value().command = std::make_unique<GroupedStep>(std::move(added.value().command), key, label);
        }
        Status status = apply_authored(std::move(added), "add");
        std::vector<ActorId> placed;
        for (const model::Actor& a : document().actors) {
            if (!present.contains(static_cast<u32>(a.id))) placed.push_back(a.id);
        }
        if (status.ok() && placed.size() == 1) select(placed, SelectMode::Replace);
        if (status.ok() && tmpl && placed.size() == 1) {
            const persist::PlacedCopy copy{placed.front(), &*tmpl};
            const Status linked = link_copies(std::span<const persist::PlacedCopy>(&copy, 1), *source, key, label);
            for (const Diagnostic& d : linked.diagnostics()) status.add(d);
        } else if (status.ok()) {
            report_missing_references(placed, status);
        }
        return status;
    }
    if (!ops_.add_template || !ops_.reparent || !ops_.palette_template) {
        return refuse("UI.EDIT.UNAVAILABLE", "Placing an object with parts is not available in this build.");
    }
    Result<persist::ActorTemplate> root = ops_.palette_template(entry);
    if (!root.has_value()) return Status(std::vector<Diagnostic>(root.diagnostics().begin(), root.diagnostics().end()));
    if (!source) {
        return refuse("UI.EDIT.UNAVAILABLE", "Placing an object with parts is not available in this build.");
    }
    std::vector<const persist::ActorTemplate*> templates{&root.value()};
    std::vector<std::optional<std::size_t>> parents{std::nullopt};
    for (const importers::PaletteChild& child : children) {
        templates.push_back(&child.actor);
        parents.push_back(child.parent);
    }
    return place_linked(templates, [&](std::size_t i) {
        if (i == 0) return ops_.add(document(), entry, at);
        return ops_.add_template(document(), children[i - 1].actor, children[i - 1].world);
    }, parents, "Add", *source);
}

Status EditorController::add_spawn(model::gameplay::Team team, std::optional<Trs> where) {
    return place_spawn(team, where, false, std::nullopt);
}

Status EditorController::add_spawn_at(model::gameplay::Team team, const Trs& at) { return place_spawn(team, at, true, std::nullopt); }

Status EditorController::restore_from_kit(std::string_view key, Vec3 near) {
    Trs at{};
    at.pos = near;
    // A kit that stands alone lands with its own object at `near`, as when it is dropped by hand; its anchor is elsewhere.
    for (const Result<kits::Kit>& kit : kits::read_kits(kits_directory()))
        if (kit.has_value() && kit.value().key == key && stands_alone(kit.value())) at = kit_drop_pose(kit.value(), near, donor_level(kit.value().source));
    // add_kits brings the missing pieces of any kit this one needs along (KIT.REQUIRES.ADDED names it).
    if (key != "combat_match") return add_kit(key, at, persist::KitFill::MissingOnly);
    BatchScope whole(*this, "Add Combat match", false);
    Status     added = add_kit(key, at, persist::KitFill::MissingOnly);
    const bool complete = !added.ok() && added.diagnostics().size() == 1 && added.diagnostics().front().code == "KIT.NOTHING_TO_ADD"
                          && nothing_ends_combat_round(document(), *session_.graphs(), session_.map_name());
    if (!added.ok() && !complete) return added;
    const Status ends = complete_combat_round(*this);
    whole.commit();
    return ends.ok() ? (complete ? Status{} : added) : ends;
}

Status EditorController::add_missing_spawns(Vec3 near) {
    const model::SpawnShortfall need = validator_.spawn_shortfall();
    // Each spawn is authored against the Document the previous one left, so they share a key: one undo step.
    const CommandId group{0x8000'0000'0000'0000ull | ++paste_serial_};
    Status status;
    bool   borrowed = false;
    float  row = 0;
    const auto place = [&](model::gameplay::Team team, u32 count, std::optional<u32> id) {
        for (u32 i = 0; i < count && status.ok(); ++i) {
            Trs at{};
            at.pos = {near.x + 1.5f * static_cast<float>(i), near.y, near.z + 1.5f * row};
            const Status added = place_spawn(team, at, true, id, group);
            for (const Diagnostic& d : added.diagnostics()) {
                if (d.code == "GAMEPLAY.SPAWN.BORROWED" && std::exchange(borrowed, true)) continue;
                status.add(d);
            }
        }
        ++row;
    };
    for (const auto& [team, count] : need.per_team) {
        switch (team) {
            case model::SpawnTeam::Blue: place(model::gameplay::Team::Blue, count, std::nullopt); break;
            case model::SpawnTeam::Orange: place(model::gameplay::Team::Orange, count, std::nullopt); break;
            case model::SpawnTeam::Spectator: place(model::gameplay::Team::Spectator, count, std::nullopt); break;
            case model::SpawnTeam::Social:
            case model::SpawnTeam::Social4: place(model::gameplay::Team::Social, count, std::nullopt); break;
            default: break;
        }
    }
    if (need.primary) place(model::gameplay::Team::Blue, 1, model::gameplay::kUnsetId);
    return status;
}

Status EditorController::place_spawn(model::gameplay::Team team, std::optional<Trs> where, bool exactly_at, std::optional<u32> id,
                                     CommandId group) {
    if (!ops_.add_template) return refuse("UI.EDIT.UNAVAILABLE", "Adding spawn points is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const auto refused = [this](std::span<const Diagnostic> diagnostics) {
        Status status;
        for (const Diagnostic& d : diagnostics) {
            note_action({d.severity, d.code, d.message, {}});
            status.add(d);
        }
        return status;
    };
    Result<model::gameplay::SpawnPlan> plan = model::gameplay::plan_spawn(document(), team);
    const model::Document* donor = &document();
    std::string            borrowed_from;
    if (!plan.has_value() && plan.diagnostics()[0].code == "GAMEPLAY.SPAWN.NO_PROTOTYPE") {
        for (const std::string& level : donor_level_names()) {
            const model::Document* other = donor_level(level);
            if (other == nullptr) continue;
            Result<model::gameplay::SpawnPlan> borrowed = model::gameplay::plan_spawn(document(), team, *other);
            if (!borrowed.has_value()) continue;
            plan = std::move(borrowed);
            donor = other;
            borrowed_from = level;
            break;
        }
        if (borrowed_from.empty()) {
            return refused(std::vector<Diagnostic>{{Severity::Blocking, "GAMEPLAY.SPAWN.NO_PROTOTYPE",
                                                    "No spawn point to copy: this level has none, and no stock level in the "
                                                    "extracted game files has one either (check the game files folder in Settings).",
                                                    {}, {}}});
        }
    }
    if (!plan.has_value()) return refused(plan.diagnostics());
    Result<persist::ActorTemplate> copy = persist::template_from_actor(*donor, plan.value().prototype);
    if (!copy.has_value()) return refused(copy.diagnostics());
    // An id of kUnsetId with the flag cleared is the primary as mpl_arena_a stores it.
    const Status stamped = model::gameplay::stamp_spawn(copy.value().components, id.value_or(plan.value().id));
    if (!stamped.ok()) return refused(stamped.diagnostics());

    std::string team_word(model::gameplay::team_name(team));
    std::transform(team_word.begin(), team_word.end(), team_word.begin(),
                   [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    copy.value().name = id == model::gameplay::kUnsetId ? std::string("spawn_primary")
                                                        : "spawn_" + team_word + "_" + std::to_string(plan.value().slot);
    Transform at{};
    std::unordered_set<u32> present;
    for (const model::Actor& a : document().actors) present.insert(static_cast<u32>(a.id));
    if (const model::Actor* source = model::find_actor(*donor, plan.value().prototype)) at = source->transform;
    if (where && exactly_at) {
        at.pos = where->pos;
    } else if (donor == &document()) {
        at.pos.x += 1.5f;   // beside its source rather than inside it, so it can be seen and picked
    } else if (where) {
        at.pos = where->pos;
    }

    Status status = apply_grouped(ops_.add_template(document(), copy.value(), at), group, "Add spawn points", "add spawn point");
    if (status.ok() && !borrowed_from.empty()) {
        status.add(Diagnostic{Severity::Info, "GAMEPLAY.SPAWN.BORROWED",
                              "This level had no spawn point to copy, so the new one is a copy of " + borrowed_from + "'s.", {}, {}});
    }
    if (status.ok()) {
        for (const model::Actor& a : document().actors) {
            if (!present.contains(static_cast<u32>(a.id))) {
                const ActorId placed = a.id;
                select(std::span<const ActorId>(&placed, 1), SelectMode::Replace);
                break;
            }
        }
    }
    return status;
}

static std::string older_zones_notice(std::span<const codecs::MarkedZone> zones) {
    const auto count = [&](bool codecs::MarkedZone::*which) { return static_cast<std::size_t>(std::ranges::count(zones, true, which)); };
    const auto counted = [](std::size_t n) { return std::to_string(n) + (n == 1 ? " trigger zone" : " trigger zones"); };
    const std::size_t moves = count(&codecs::MarkedZone::moves), unsure = count(&codecs::MarkedZone::unsure);
    std::string notice = "Repaired " + counted(zones.size()) + " saved by an older editor: when an object moves, its zone now moves with it in the game too.";
    if (moves != 0) notice += " In the game, " + counted(moves) + " stood away from " + (moves == 1 ? "its object and is" : "their objects and are") + " now where the map view shows " + (moves == 1 ? "it." : "them.");
    if (unsure != 0) notice += " Check map asks about the place of " + counted(unsure) + ".";
    return notice + " Undo puts the old zones back.";
}

void EditorController::heal_placed_objects(Status& status) {
    // Before the other repair: that one works on the zones' rows as these leave them.
    if (std::vector<codecs::MarkedZone> zones = codecs::older_zones_marked(document()); !zones.empty()) {
        const PublishOnce once(hold_publish_, [this] { publish_changes(); });
        const std::string notice = older_zones_notice(zones);
        const std::string label = "Repair trigger zones saved by an older editor";
        const CommandId   key{0x8000'0000'0000'0000ull | ++paste_serial_};
        Status            marked;
        for (codecs::MarkedZone& one : zones) {
            Result<persist::AuthoredCommand> step = persist::author_replace_component(document(), one.actor, std::move(one.zone), label);
            marked = apply_grouped(std::move(step), key, label, "repair");
            if (!marked.ok()) break;
        }
        const Diagnostic told = marked.ok() ? Diagnostic{Severity::Info, "UI.OPEN.ZONES_REPAIRED", notice, {}, {}}
                                            : Diagnostic{Severity::Warning, "UI.OPEN.ZONES_UNREPAIRED",
                                                         "A trigger zone saved by an older editor could not be repaired, so in the game it may stand away from its object: "
                                                             + marked.diagnostics().front().message, {}, {}};
        status.add(told);
        issues_.push_back({told.severity, told.code, told.message, {}});
    }
    const std::vector<ActorId> broken = placed_objects_needing_repair(document());
    if (broken.empty()) return;
    const PublishOnce once(hold_publish_, [this] { publish_changes(); });
    std::string borrowed_from;
    Result<persist::ActorTemplate> placed = placed_template("placed_object", borrowed_from);
    const std::size_t depth = session_.commands().undo_depth();
    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::string label = "Repair objects saved by an older editor";
    Status repaired;
    for (ActorId id : broken) {
        if (!placed.has_value()) break;
        Result<std::vector<persist::AuthoredCommand>> steps = author_placed_object_repair(document(), id, placed.value());
        if (!steps.has_value()) {
            repaired = Status(std::vector<Diagnostic>(steps.diagnostics().begin(), steps.diagnostics().end()));
            break;
        }
        for (persist::AuthoredCommand& step : steps.value()) {
            step.command = std::make_unique<GroupedStep>(std::move(step.command), key, label);
            repaired = apply_authored(Result<persist::AuthoredCommand>(std::move(step)), "repair");
            if (!repaired.ok()) break;
        }
        if (!repaired.ok()) break;
    }
    if (!placed.has_value() || !repaired.ok()) {
        while (session_.commands().undo_depth() > depth) undo();
        session_.commands().discard_redo();
        const std::span<const Diagnostic> why = placed.has_value() ? repaired.diagnostics() : placed.diagnostics();
        const std::string notice = std::to_string(broken.size()) + " object(s) saved by an older editor have no transform, so the "
                                   "game will not load this map, and they could not be repaired: "
                                   + (why.empty() ? std::string("no reason was given") : why.front().message)
                                   + " Delete them and add them again.";
        status.add(Diagnostic{Severity::Warning, "UI.OPEN.PLACED_UNREPAIRED", notice, {}, {}});
        issues_.push_back({Severity::Warning, "UI.OPEN.PLACED_UNREPAIRED", notice, {}});
        return;
    }
    const std::string notice = "Repaired " + std::to_string(broken.size()) + (broken.size() == 1 ? " object" : " objects")
                               + " saved by an older editor: placed sounds, triggers and effects now carry the transform"
                                 " (and trigger flags) new ones get, without which the game fails to load the map or the"
                                 " trigger never fires. Undo puts the old objects back.";
    status.add(Diagnostic{Severity::Info, "UI.OPEN.PLACED_REPAIRED", notice, {}, {}});
    issues_.push_back({Severity::Info, "UI.OPEN.PLACED_REPAIRED", notice, {}});
}

Result<persist::ActorTemplate> EditorController::placed_template(std::string name, std::string& borrowed_from) const {
    Result<persist::ActorTemplate> placed = placed_actor_template(document(), name);
    if (placed.has_value()) return placed;
    for (const std::string& level : donor_level_names()) {
        const model::Document* other = donor_level(level);
        if (other == nullptr) continue;
        Result<persist::ActorTemplate> borrowed = placed_actor_template(*other, name);
        if (!borrowed.has_value()) continue;
        borrowed_from = level;
        return borrowed;
    }
    return placed;
}

Status EditorController::add_event_volume(const Trs& at, Result<model::ComponentInstance> volume, std::string_view name,
                                          std::string_view label_text) {
    if (!ops_.add_template) return refuse("UI.EDIT.UNAVAILABLE", "Adding this object is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const auto refused = [this](std::span<const Diagnostic> diagnostics) {
        Status status;
        for (const Diagnostic& d : diagnostics) {
            note_action({d.severity, d.code, d.message, {}});
            status.add(d);
        }
        return status;
    };
    std::string borrowed_from;
    Result<persist::ActorTemplate> bare = placed_template(std::string(name), borrowed_from);
    if (!bare.has_value()) return refused(bare.diagnostics());
    if (!volume.has_value()) return refused(volume.diagnostics());

    const std::size_t depth = session_.commands().undo_depth();
    std::unordered_set<u32> present;
    for (const model::Actor& a : document().actors) present.insert(static_cast<u32>(a.id));
    // The component needs the object's id, so the two steps apply one after the other under one key.
    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::string label(label_text);
    std::string what = label;
    for (char& c : what) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    Result<persist::AuthoredCommand> added = ops_.add_template(document(), bare.value(), at);
    if (added.has_value()) added.value().command = std::make_unique<GroupedStep>(std::move(added.value().command), key, label);
    Status status = apply_authored(std::move(added), what);
    if (!status.ok()) return status;
    std::optional<ActorId> placed;
    for (const model::Actor& a : document().actors) {
        if (!present.contains(static_cast<u32>(a.id))) placed = a.id;
    }
    if (!placed) return refuse("UI.PLACE.TRIGGER", "The new object was not added.");
    Result<persist::AuthoredCommand> boxed = persist::author_add_component(document(), *placed, std::move(volume.value()), label);
    if (boxed.has_value()) boxed.value().command = std::make_unique<GroupedStep>(std::move(boxed.value().command), key, label);
    status = apply_authored(std::move(boxed), what);
    // A refused component (no table this build can make, ...) must not leave the bare object behind.
    if (!status.ok() && !g_mutant_place_no_rollback && session_.commands().undo_depth() != depth) {
        undo();
        session_.commands().discard_redo();
        return status;
    }
    select(std::span<const ActorId>(&*placed, 1), SelectMode::Replace);
    if (status.ok() && !borrowed_from.empty()) {
        status.add(Diagnostic{Severity::Info, "UI.PLACE.BORROWED",
                              "This level had no object to copy a blank object from, so the new object is a copy of "
                                  + borrowed_from + "'s barest object.", {}, {}});
    }
    return status;
}

Status EditorController::add_trigger_volume(const Trs& at) {
    return add_event_volume(at, trigger_volume_component(), "trigger_volume", "Add trigger zone");
}

Status EditorController::add_land_zone(LandZone zone, const Trs& at) {
    return add_event_volume(at, land_zone_component(zone), land_zone_object_name(zone), land_zone_label(zone));
}

Status EditorController::add_ambient_sound(u32 event, const Trs& at) {
    const std::shared_ptr<const SoundEventCatalog> catalog = sound_events();
    if (catalog->empty()) return refuse("UI.AUDIO.EVENTS_MISSING", sound_events_unavailable());
    return add_event_volume(at, ambient_sound_component(*catalog, {event, catalog->audible_distance_for(event)}),
                            audio_object_name(AudioKind::AmbientSound), audio_label(AudioKind::AmbientSound));
}

Status EditorController::add_sound_point(const Trs& at) {
    // 1 is the unit size the CSoundCR card scales from.
    return add_event_volume(at, sound_point_component(1.f), audio_object_name(AudioKind::SoundPoint), audio_label(AudioKind::SoundPoint));
}

Status EditorController::add_particle_effect(u64 effect, const Trs& at, std::optional<ActorId> on) {
    const std::shared_ptr<const importers::EffectCatalog> catalog = effect_catalog();
    if (catalog == nullptr || catalog->all().empty()) return refuse("PARTICLE.CATALOG_MISSING", effect_catalog_unavailable());
    if (!on) return add_event_volume(at, particle_effect_component(*catalog, effect), "particle_effect", "Add Particle Effect");
    if (!ops_.add_template) return refuse("UI.EDIT.UNAVAILABLE", "Adding this object is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Actor* host = model::find_actor(document(), *on);
    if (host == nullptr) return refuse("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    Result<model::ComponentInstance> row = particle_effect_component(*catalog, effect, inspect::world_to_local(host->transform, at.pos));
    if (!row.has_value()) {
        Status status;
        for (const Diagnostic& d : row.diagnostics()) {
            note_action({d.severity, d.code, d.message, {}});
            status.add(d);
        }
        return status;
    }
    const ActorId placed = *on;
    Status status = apply_authored(persist::author_add_component(document(), placed, std::move(row.value()), "Add Particle Effect"),
                                   "add particle effect");
    if (status.ok()) select(std::span<const ActorId>(&placed, 1), SelectMode::Replace);
    return status;
}

namespace {

std::string zone_bus_problem(std::span<const u32> buses, u32 bus) {
    if (std::ranges::binary_search(buses, bus)) return {};
    if (sound_events()->aux_buses().empty()) {
        return "The game's sound banks are still being read, so only the reverbs this level's zones already use can be picked.";
    }
    return aux_bus_label(bus) + " is not an auxiliary bus of the game's sound banks.";
}

std::optional<u32> default_zone_bus(const codecs::SoundVolumesData& zones, std::span<const u32> banks) {
    std::vector<u32> used;
    for (const codecs::SoundVolume& v : zones.volumes) {
        if (!v.aux_sends.empty()) used.push_back(v.aux_sends.front().bus);
    }
    std::ranges::sort(used);
    std::optional<u32> best;
    std::size_t best_run = 0;
    for (std::size_t i = 0, j = 0; i < used.size(); i = j) {
        while (j < used.size() && used[j] == used[i]) ++j;
        if (j - i > best_run) {
            best_run = j - i;
            best = used[i];
        }
    }
    if (!best && !banks.empty()) best = banks.front();
    return best;
}

}  // namespace

std::optional<codecs::SoundVolumesData> EditorController::sound_zones() const {
    if (!session_.is_open()) return std::nullopt;
    return persist::sound_zones(document());
}

std::vector<u32> EditorController::sound_zone_buses() const {
    const std::shared_ptr<const SoundEventCatalog> catalog = sound_events();
    std::vector<u32> buses(catalog->aux_buses().begin(), catalog->aux_buses().end());
    if (const std::optional<codecs::SoundVolumesData> zones = sound_zones()) {
        for (const codecs::SoundVolume& v : zones->volumes) {
            for (const codecs::SoundAuxSend& send : v.aux_sends) buses.push_back(send.bus);
        }
    }
    std::ranges::sort(buses);
    buses.erase(std::unique(buses.begin(), buses.end()), buses.end());
    return buses;
}

Status EditorController::add_sound_zone(const persist::SoundZoneBox& box, std::optional<u32> bus, f32 level, u32* index) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::optional<codecs::SoundVolumesData> zones = sound_zones();
    if (!zones) return refuse("UI.AUDIO.NO_SCENE", "This level's scene file could not be read, so it cannot hold sound zones. Re-import the level.");
    if (!bus) bus = default_zone_bus(*zones, sound_events()->aux_buses());
    if (!bus) return refuse("UI.AUDIO.ZONE_BUS", "No reverb to pick yet: the game's sound banks are still being read and this level has no zone to copy one from.");
    if (std::string why = zone_bus_problem(sound_zone_buses(), *bus); !why.empty()) return refuse("UI.AUDIO.ZONE_BUS", std::move(why));
    zones->volumes.push_back(persist::new_sound_zone(*zones, box, *bus, level));
    const u32 at = static_cast<u32>(zones->volumes.size() - 1);
    persist::SoundZoneEdit values;   // the same rules as an edit: a size above 0, a level from 0 to 1
    values.center = box.center;
    values.half_extents = box.half;
    values.level = level;
    if (std::string why = persist::apply_sound_zone_edit(*zones, at, values); !why.empty()) return refuse("UI.AUDIO.ZONE", std::move(why));
    Status status = apply_authored(persist::author_sound_zones(document(), *zones, "Add Reverb Zone"), "new sound zone");
    if (status.ok() && index != nullptr) *index = at;
    return status;
}

Status EditorController::set_sound_zone(u32 index, const persist::SoundZoneEdit& edit) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::optional<codecs::SoundVolumesData> zones = sound_zones();
    if (!zones) return refuse("UI.AUDIO.NO_SCENE", "This level's scene file could not be read, so its sound zones cannot be edited. Re-import the level.");
    if (edit.bus) {
        if (std::string why = zone_bus_problem(sound_zone_buses(), *edit.bus); !why.empty()) return refuse("UI.AUDIO.ZONE_BUS", std::move(why));
    }
    if (std::string why = persist::apply_sound_zone_edit(*zones, index, edit); !why.empty()) return refuse("UI.AUDIO.ZONE", std::move(why));
    return apply_authored(persist::author_sound_zones(document(), *zones, "Edit Sound Zone"), "sound zone edit");
}

Status EditorController::delete_sound_zone(u32 index) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::optional<codecs::SoundVolumesData> zones = sound_zones();
    if (!zones || index >= zones->volumes.size()) return refuse("UI.AUDIO.ZONE", "That echo area is no longer in this map.");
    zones->volumes.erase(zones->volumes.begin() + static_cast<std::ptrdiff_t>(index));
    return apply_authored(persist::author_sound_zones(document(), *zones, "Delete echo area"), "echo area delete");
}

Status EditorController::set_ambient_sound(ActorId id, AmbientSoundFields fields) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::ComponentInstance* row = nullptr;
    for (const model::Actor& actor : document().actors) {
        if (actor.id != id) continue;
        for (const model::ComponentInstance& c : actor.components) {
            if (ambient_sound_fields(c)) {
                row = &c;
                break;
            }
        }
        break;
    }
    if (row == nullptr) return refuse("UI.AUDIO.NOT_AMBIENT", "That object has no ambient sound.");
    if (fields.event != ambient_sound_fields(*row)->event) {
        const std::shared_ptr<const SoundEventCatalog> catalog = sound_events();
        if (catalog->empty()) return refuse("UI.AUDIO.EVENTS_MISSING", sound_events_unavailable());
        if (catalog->find(fields.event) == nullptr) return refuse("UI.AUDIO.UNKNOWN_SOUND", "That sound is neither a game sound nor a sound of this project.");
    }
    if (!(fields.audible_distance > 0.f) || !std::isfinite(fields.audible_distance)) return refuse("UI.AUDIO.DISTANCE", "An ambient sound needs an audible distance above 0 m.");
    std::optional<model::ComponentInstance> after = with_ambient_sound_fields(*row, fields);
    if (!after) return refuse("UI.AUDIO.NO_LAYOUT", "This editor build's CAmbientSoundCR layout has no sound event or distance.");
    return apply_authored(persist::author_replace_component(document(), id, std::move(*after), "Edit Ambient Sound"), "edit ambient sound");
}

Status EditorController::fix_ambient_sound_distance(ActorId id) {
    for (const model::Actor& actor : document().actors) {
        if (actor.id != id) continue;
        for (const model::ComponentInstance& c : actor.components) {
            const std::optional<AmbientSoundFields> f = ambient_sound_fields(c);
            if (!f) continue;
            const f32 distance = sound_events()->audible_distance_for(f->event);
            if (!(distance > 0.f)) break;
            return set_ambient_sound(id, {f->event, distance});
        }
    }
    return refuse("UI.AUDIO.NO_FIX", "No stock audible distance is known for this ambient sound; set it in its card.");
}

Status EditorController::add_teleport(const Trs& at) {
    if (!ops_.add_template) return refuse("UI.EDIT.UNAVAILABLE", "Adding teleports is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    Result<ui::TeleportParts> parts = ui::teleport_parts(document());
    std::string borrowed_from;
    if (!parts.has_value()) {
        for (const std::string& level : donor_level_names()) {
            const model::Document* other = donor_level(level);
            if (other == nullptr) continue;
            Result<ui::TeleportParts> borrowed = ui::teleport_parts(*other);
            if (!borrowed.has_value()) continue;
            parts = std::move(borrowed);
            borrowed_from = level;
            break;
        }
    }
    if (!parts.has_value()) {
        Status status;
        for (const Diagnostic& d : parts.diagnostics()) {
            note_action({d.severity, d.code, d.message, {}});
            status.add(d);
        }
        return status;
    }
    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::string label = "Add Teleport / Spawn point";
    const auto place = [&](const persist::ActorTemplate& from, const Trs& where, std::optional<ActorId>& placed) {
        std::unordered_set<u32> present;
        for (const model::Actor& a : document().actors) present.insert(static_cast<u32>(a.id));
        Result<persist::AuthoredCommand> added = ops_.add_template(document(), from, where);
        if (added.has_value()) added.value().command = std::make_unique<GroupedStep>(std::move(added.value().command), key, label);
        Status status = apply_authored(std::move(added), "add teleport");
        for (const model::Actor& a : document().actors) {
            if (!present.contains(static_cast<u32>(a.id))) placed = a.id;
        }
        return status;
    };
    Trs spot = at;
    spot.pos.x += ui::kTeleportDestinationOffset;
    std::optional<ActorId> destination, orb;
    Status status = place(parts.value().destination, spot, destination);
    if (!status.ok()) return status;
    if (!destination) return refuse("UI.PLACE.TELEPORT", "The teleport's destination was not added.");
    status = place(parts.value().orb, at, orb);
    if (!status.ok()) return status;
    if (!orb) return refuse("UI.PLACE.TELEPORT", "The teleport's spawn orb was not added.");
    const u64 locator = static_cast<u64>(model::find_actor(document(), *destination)->nodeid);
    Result<persist::AuthoredCommand> pointed = ui::author_orb_destination(document(), *orb, locator);
    if (pointed.has_value()) pointed.value().command = std::make_unique<GroupedStep>(std::move(pointed.value().command), key, label);
    status = apply_authored(std::move(pointed), "add teleport");
    select(std::span<const ActorId>(&*orb, 1), SelectMode::Replace);
    if (status.ok() && !borrowed_from.empty()) {
        status.add(Diagnostic{Severity::Info, "UI.PLACE.BORROWED",
                              "This level had no spawn orb to copy, so the teleport is a copy of one in " + borrowed_from + ".", {}, {}});
    }
    return status;
}

Status EditorController::delete_selected() { return delete_picked(false); }

Status EditorController::delete_picked(bool keep_mover_scripts) {
    if (shape_group_selected(selection_)) return shape_group_refusal();
    const std::vector<LightId> lights(selection_.lights().begin(), selection_.lights().end());
    if (selection_.empty()) return lights.empty() ? Status{} : delete_lights(lights);
    if (!ops_.remove) return refuse("UI.EDIT.UNAVAILABLE", "Delete is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (std::optional<std::string> why = validator_.delete_refusal(selection_.actors())) {
        return refuse("VAL.SPAWN.DELETE", std::move(*why));
    }
    const auto removal = [&] { return keep_mover_scripts ? ops_.remove(document(), selection_.actors()) : author_removal(selection_.actors()); };
    if (lights.empty()) return apply_authored(removal(), "delete");

    // §7.5: the selected objects and lights leave in one undo entry. The objects go first, so a selected light
    // attached to a deleted object is detached by that step and then deleted; undo runs the steps back in reverse.
    end_light_edit();
    Result<persist::AuthoredCommand> gone_actors = removal();
    if (!gone_actors.has_value()) return apply_authored(std::move(gone_actors), "delete");
    Result<persist::AuthoredCommand> gone_lights = persist::author_delete_lights(document(), lights, "Delete lights");
    if (!gone_lights.has_value()) return apply_authored(std::move(gone_lights), "delete");
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(gone_actors.value()));
    parts.push_back(std::move(gone_lights.value()));
    return apply_authored(persist::author_compound(std::move(parts), "Delete"), "delete");
}

Status EditorController::remove_inherited_sound(persist::InheritedSound which, std::span<const kits::Kit> kits, bool keep_script_host_sounds) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (!sound_owners_) {
        return refuse("IH.CARRIED_UNREAD", "The player customization table of this level could not be read, so the sounds "
                      "the game needs to load the level cannot be told apart. Nothing was removed.");
    }
    return apply_authored(persist::author_remove_inherited_sound(document(), kits, which, *sound_owners_, keep_script_host_sounds),
                          "removal of inherited " + std::string(persist::inherited_sound_words(which)));
}

u64 EditorController::model_skeleton(u64 model) const {
    if (const auto it = model_skeletons_.find(model); it != model_skeletons_.end()) return it->second;
    const importers::CatalogModel* known = resource_catalog_ != nullptr ? resource_catalog_->model(model) : nullptr;
    return known != nullptr ? known->skeleton_key : 0;
}

std::vector<const importers::CatalogModel*> EditorController::other_level_models(u64 own) const {
    std::vector<const importers::CatalogModel*> out;
    if (resource_catalog_ == nullptr) return out;
    const u64 skeleton = model_skeleton(own);
    for (const importers::CatalogModel& m : resource_catalog_->models()) {
        if (m.model != own && m.skeleton_key == skeleton) out.push_back(&m);
    }
    return out;
}

std::span<const u64> EditorController::sound_owners() const noexcept {
    return sound_owners_ ? std::span<const u64>(*sound_owners_) : std::span<const u64>();
}

Status EditorController::remove_sound_volumes() {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    return apply_authored(persist::author_remove_sound_volumes(document()), "removal of inherited sound volumes");
}

Status EditorController::move_actors(std::span<const ActorId> ids, std::span<const Transform> to) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (ids.size() != to.size()) return refuse("UI.EDIT.BAD_ARGS", "Each moved object needs one transform.");
    std::vector<inspect::ActorMove> moves;
    std::vector<ActorNameHash>      nodeids;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const model::Actor* actor = session_.commands().editor().actor(ids[i]);
        if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "An object to move no longer exists.");
        if (same_transform(actor->transform, to[i])) continue;
        moves.push_back({ids[i], actor->transform, to[i]});
        nodeids.push_back(actor->nodeid);
    }
    if (moves.empty()) return {};
    return commit_moves(std::move(moves), nodeids, "Move");
}

Status EditorController::delete_actors(std::span<const ActorId> ids) {
    if (ids.empty()) return {};
    if (!ops_.remove) return refuse("UI.EDIT.UNAVAILABLE", "Delete is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (std::optional<std::string> why = validator_.delete_refusal(ids)) return refuse("VAL.SPAWN.DELETE", std::move(*why));
    end_light_edit();
    return apply_authored(author_removal(ids), "delete");
}

namespace {
std::atomic<u64> g_agent_group_serial{0};
}

BatchScope::BatchScope(EditorController& c, std::string label) : BatchScope(c, std::move(label), true) {}

BatchScope::BatchScope(EditorController& c, std::string label, bool agent)
    : c_(c), keep_selection_(!agent), agent_(agent), map_(c.session_.generation()) {
    c_.end_light_edit();
    c_.end_material_edit();
    depth_       = c_.session_.commands().undo_depth();
    if (c_.session_.agent_group_open()) {
        if (depth_ > 0) --depth_;
        held_ = static_cast<i32>(c_.session_.commands().commands_above(depth_));
    }
    issue_count_ = c_.issues_.size();
    selection_.assign(c_.selection_.actors().begin(), c_.selection_.actors().end());
    label_       = agent ? "Agent: " + label : std::move(label);
    rule_steps_  = c_.rule_undo_.size();
    label_steps_ = c_.label_undo_.size();
    mode_before_  = c_.session_.mode_spec();
    rules_before_ = c_.session_.rule_edits();
    rule_redo_    = std::exchange(c_.rule_redo_, {});
    label_redo_   = std::exchange(c_.label_redo_, {});
    if (nested()) return;
    // The top bit keeps agent keys apart from the small serial keys gestures use.
    const CommandId key{(u64{1} << 63) | ++g_agent_group_serial};
    c_.session_.stash_redo();
    c_.session_.begin_agent_group(key, label_);
}

BatchScope::~BatchScope() {
    if (open_) rollback();
}

bool BatchScope::empty() const { return commands() == 0; }

void BatchScope::commit() {
    if (open_) close(true);
}

void BatchScope::rollback() {
    if (open_) close(false);
}

std::size_t BatchScope::commands() const {
    if (map_replaced()) return 0;
    const std::size_t above = c_.session_.commands().commands_above(depth_);
    const std::size_t held = nested() ? static_cast<std::size_t>(held_) : 0;
    return above > held ? above - held : 0;
}

bool BatchScope::unwind_to(std::size_t keep_commands) {
    if (!open_) return true;
    if (map_replaced()) {
        close(false);
        return true;
    }
    // A light or material edit still open belongs to the batch: it lands in the group before the unwind.
    c_.end_light_edit();
    c_.end_material_edit();
    c_.session_.end_agent_group();
    bool reverted = false;
    while (commands() > keep_commands && c_.session_.drop_last_command(depth_)) reverted = true;
    if (reverted) c_.publish_changes();
    if (!empty()) return false;
    close(false);
    return true;
}

void BatchScope::close(bool committed) {
    open_ = false;
    if (publish_once_) c_.hold_publish_ = false;
    if (map_replaced()) return;
    const bool applied = !empty();
    if (!nested()) c_.session_.end_agent_group();
    c_.end_light_edit();
    c_.end_material_edit();
    if (!committed && applied) {
        if (nested()) {
            while (!empty() && c_.session_.drop_last_command(depth_)) {}
        } else {
            while (!empty() && c_.session_.undo()) {}
            c_.session_.discard_redo();
        }
        c_.publish_changes();
    } else if (publish_once_) {
        c_.publish_changes();
    }
    const bool side_applied = side_edited();
    if (!committed) revert_side_edits();
    else if (!nested()) join_side_edits(applied);
    if (nested()) return;
    if (committed && (applied || side_applied)) {
        c_.session_.drop_redo_stash();
    } else {
        c_.session_.restore_redo();
        c_.rule_redo_  = std::move(rule_redo_);
        c_.label_redo_ = std::move(label_redo_);
    }
    if (!agent_) return;
    std::vector<Issue>& live = c_.issues_;
    std::vector<Issue>  kept(live.begin(), live.begin() + std::min(issue_count_, live.size()));
    for (std::size_t i = issue_count_; i < live.size(); ++i) {
        // The user's edits refused under a sliced batch's lock are theirs to read, not the batch's.
        if (live[i].code == "UI.EDIT.AGENT_APPLYING") {
            kept.push_back(std::move(live[i]));
            continue;
        }
        if (committed && live[i].severity == Severity::Blocking) kept.push_back(live[i]);
        issues_.push_back(std::move(live[i]));
    }
    live = std::move(kept);
    if (!keep_selection_ || !committed) {
        std::vector<ActorId> still;
        for (ActorId id : selection_) {
            if (c_.session_.commands().editor().actor(id) != nullptr) still.push_back(id);
        }
        const std::span<const ActorId> now = c_.selection_.actors();
        if (!std::equal(now.begin(), now.end(), still.begin(), still.end())) c_.select(still, SelectMode::Replace);
    }
}

bool BatchScope::side_edited() const {
    return !map_replaced() && (c_.rule_undo_.size() != rule_steps_ || c_.label_undo_.size() != label_steps_);
}

void BatchScope::revert_side_edits() {
    while (c_.label_undo_.size() > label_steps_) {
        c_.put_labels(c_.label_undo_.back(), false);
        c_.label_undo_.pop_back();
    }
    if (c_.rule_undo_.size() > rule_steps_) {
        c_.rule_undo_.erase(c_.rule_undo_.begin() + static_cast<std::ptrdiff_t>(rule_steps_), c_.rule_undo_.end());
        c_.put_mode(mode_before_, rules_before_);
    }
}

void BatchScope::join_side_edits(bool joins_doc_step) {
    const std::size_t made = c_.rule_undo_.size() - rule_steps_;
    // An agent batch is one step labelled "Agent: <label>" even when its only edit is a mode edit, and the names it gives
    // are undone with its objects.
    const bool names_join = joins_doc_step && !map_replaced() && c_.label_undo_.size() > label_steps_;
    if (!names_join && (made == 0 || (made == 1 && !joins_doc_step && !agent_))) return;
    EditorController::RuleEdit joined;
    joined.mode = EditorController::RuleEdit::ModeSwap{mode_before_, c_.session_.mode_spec(), rules_before_, c_.session_.rule_edits(), label_, false};
    joined.doc_depth      = c_.session_.commands().undo_depth();
    joined.serial         = ++c_.side_serial_;
    joined.joins_doc_step = joins_doc_step;
    joined.agent          = agent_;
    c_.rule_undo_.erase(c_.rule_undo_.begin() + static_cast<std::ptrdiff_t>(rule_steps_), c_.rule_undo_.end());
    const bool net_change = joined.mode->before != joined.mode->after || joined.mode->rules_before != joined.mode->rules_after;
    if (!joins_doc_step && !net_change) return;
    const auto names = c_.label_undo_.begin() + static_cast<std::ptrdiff_t>(std::min(label_steps_, c_.label_undo_.size()));
    joined.names.assign(std::make_move_iterator(names), std::make_move_iterator(c_.label_undo_.end()));
    c_.label_undo_.erase(names, c_.label_undo_.end());
    c_.rule_undo_.push_back(std::move(joined));
}

Status EditorController::duplicate_selected() { return duplicate_selected(Vec3{0.5f, 0.f, 0.f}); }

Status EditorController::duplicate_selected(Vec3 light_aside) {
    if (shape_group_selected(selection_)) return shape_group_refusal();
    const std::vector<LightId> lights(selection_.lights().begin(), selection_.lights().end());
    if (selection_.empty()) return lights.empty() ? Status{} : Status(diagnostics_of(duplicate_lights(lights, light_aside)));
    const std::vector<ActorId> ids(selection_.actors().begin(), selection_.actors().end());
    Status status = duplicate(ids);
    // Objects and lights together copy as two undo entries: the object copy is its own placement gesture.
    if (!lights.empty() && status.ok()) {
        for (const Diagnostic& d : diagnostics_of(duplicate_lights(lights, light_aside))) status.add(d);
    }
    return status;
}

Status EditorController::duplicate(std::span<const ActorId> ids) {
    if (ids.empty()) return {};
    if (!ops_.duplicate) return refuse("UI.EDIT.UNAVAILABLE", "Duplicate is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::size_t before = document().actors.size();
    Status status = apply_authored(ops_.duplicate(document(), ids), "duplicate");
    if (status.ok() && document().actors.size() > before) {
        std::vector<ActorId> copies;
        for (std::size_t i = before; i < document().actors.size(); ++i) {
            copies.push_back(document().actors[i].id);
        }
        select(copies, SelectMode::Replace);
        report_missing_references(copies, status);
    }
    return status;
}

namespace {

std::string type_label(CsNameHash system) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    return layout != nullptr ? std::string(layout->type_name) : "component " + shown_symbol(static_cast<u64>(system));
}

// "CScriptCRWin10 parameter #70", "CR15FlagCRWin10 homebaseactor.nodeid".
std::string field_label(CsNameHash system, FieldId field) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    const std::string type = type_label(system);
    if (static_cast<u32>(field) >= static_cast<u32>(registry::kFieldNestedBase)) {
        return type + " parameter #" + std::to_string(static_cast<u32>(field) - static_cast<u32>(registry::kFieldNestedBase));
    }
    if (layout != nullptr && layout->record != nullptr) {
        for (const registry::FieldSpec& f : layout->record->fields) {
            if (f.id == field) return type + " " + std::string(f.name);
        }
    }
    return type + " field #" + std::to_string(static_cast<u32>(field));
}

}  // namespace

Status EditorController::link_copies(std::span<const persist::PlacedCopy> copies, const persist::SourceLevel& source,
                                     CommandId key, const std::string& label,
                                     std::span<const model::FeatureOrigin> carried_from) {
    Status status;
    Result<persist::CopyLinks> links = persist::author_link_copies(document(), copies, source);
    if (!links.has_value()) return Status(std::vector<Diagnostic>(links.diagnostics().begin(), links.diagnostics().end()));
    const bool lookup_in_target = detail::g_paste_origins_mutant == detail::PasteOriginsMutant::LookupByNodeid;
    if (!carried_from.empty() || lookup_in_target) {
        std::vector<std::pair<ActorNameHash, ActorNameHash>> pairs;
        pairs.reserve(copies.size());
        for (const persist::PlacedCopy& c : copies) {
            const model::Actor* copy = session_.commands().editor().actor(c.copy);
            if (copy != nullptr && c.from != nullptr) pairs.emplace_back(c.from->source, copy->nodeid);
        }
        // Already sorted and unique: origins_keyed_on made them from a table that is.
        model::Document copied_from;
        copied_from.feature_origins.assign(carried_from.begin(), carried_from.end());
        const std::vector<model::FeatureOrigin> carried =
            persist::carried_origins(lookup_in_target ? document() : copied_from, pairs);
        if (std::optional<persist::AuthoredCommand> records =
                carried.empty() ? std::nullopt : persist::author_set_feature_origins(document(), carried, {}, label)) {
            links.value().edits.push_back(std::move(*records));
        }
    }
    if (!links.value().edits.empty()) {
        Result<persist::AuthoredCommand> linked = persist::author_compound(std::move(links.value().edits), label);
        if (linked.has_value()) {
            linked.value().command = std::make_unique<GroupedStep>(std::move(linked.value().command), key, label);
        }
        const Status applied = apply_authored(std::move(linked), "link");
        for (const Diagnostic& d : applied.diagnostics()) status.add(d);
    }
    if (status.ok()) {
        std::vector<ActorId> ids;
        for (const persist::PlacedCopy& c : copies) ids.push_back(c.copy);
        report_missing_references(ids, status, links.value().dangling);
    }
    return status;
}

void EditorController::report_missing_references(std::span<const ActorId> copies, Status& status,
                                                 std::span<const persist::DanglingReference> dangling) {
    const auto warn = [&](const model::Actor& copy, const std::string& field, u64 target) {
        const Diagnostic d{Severity::Warning, "UI.PLACE.REF_MISSING",
                           shown_object_name(copy) + " names object " + display_symbol(session_.names(), &document(), target) + " in its " + field
                               + ", and this level has no such object, so the reference points at nothing. Pick "
                                 "another object for it in Details, or delete " + shown_object_name(copy) + ".",
                           copy.name, {}};
        note_action({d.severity, d.code, d.message, copy.id});
        status.add(d);
    };
    std::set<std::pair<u32, u64>> reported;
    for (const persist::DanglingReference& ref : dangling) {
        const model::Actor* copy = session_.commands().editor().actor(ref.copy);
        if (copy == nullptr) continue;
        warn(*copy, field_label(ref.system, ref.field), ref.target);
        reported.emplace(static_cast<u32>(ref.copy), ref.target);
    }
    std::unordered_set<u64> present;
    for (const model::Actor& a : document().actors) present.insert(static_cast<u64>(a.nodeid));
    std::unordered_map<u64, const model::Actor*> copy_by_nodeid;
    for (ActorId id : copies) {
        if (const model::Actor* a = session_.commands().editor().actor(id)) copy_by_nodeid[static_cast<u64>(a->nodeid)] = a;
    }
    for (const model::GameplayReference& ref : model::gameplay_references(document())) {
        const auto from = copy_by_nodeid.find(static_cast<u64>(ref.from));
        if (from == copy_by_nodeid.end() || present.contains(static_cast<u64>(ref.to))) continue;
        if (reported.contains({static_cast<u32>(from->second->id), static_cast<u64>(ref.to)})) continue;
        const model::Actor& copy = *from->second;
        warn(copy, type_label(ref.system) + " " + std::string(ref.field), static_cast<u64>(ref.to));
    }
}

Status EditorController::reparent(std::span<const ActorId> ids, ActorId parent) {
    if (ids.empty()) return {};
    if (!ops_.reparent) return refuse("UI.EDIT.UNAVAILABLE", "Reparenting is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    return apply_authored(ops_.reparent(document(), ids, parent), "reparent");
}

std::string EditorController::undo_label() {
    if (!session_.is_open()) return {};
    if (const SideEdit side = next_side_edit(false); side != SideEdit::None) return side_label(side, false);
    return session_.undo_label();
}

std::string EditorController::undo_unavailable_notice() {
    if (!session_.is_open() || session_.history_cut().empty() || !undo_label().empty()) return {};
    return "Undo history before " + session_.history_cut() + " isn't available after reopening";
}

std::string EditorController::redo_label() {
    if (!session_.is_open()) return {};
    if (const SideEdit side = next_side_edit(true); side != SideEdit::None) return side_label(side, true);
    return session_.redo_label();
}

Status EditorController::copy_selection() {
    if (!session_.is_open() || (selection_.empty() && selection_.lights().empty())) return {};
    end_light_edit();
    const model::Document&     doc = document();
    const model::DocumentEditor& editor = session_.commands().editor();
    const HierarchyModel&      tree = session_.hierarchy();

    // The roots are the selected actors with no selected ancestor; each subtree is taken once,
    // parents before children, so a paste can link every copy to its copied parent.
    ActorClipboard copied;
    copied.document = generation_;
    copied.level = session_.settings().level_name;
    copied.source = persist::source_level(doc, copied.level);
    std::vector<ActorId> roots;
    for (ActorId id : selection_.actors()) {
        bool under_selected = false;
        for (const model::Actor* a = editor.actor(id); a != nullptr && a->parent; a = editor.actor(*a->parent)) {
            if (selection_.contains(*a->parent)) {
                under_selected = true;
                break;
            }
        }
        if (!under_selected && editor.actor(id) != nullptr) roots.push_back(id);
    }
    std::vector<ActorId>                 order;
    std::unordered_map<u32, std::size_t> index_of;
    const auto visit = [&](auto&& self, ActorId id) -> void {
        if (!index_of.emplace(static_cast<u32>(id), order.size()).second) return;
        order.push_back(id);
        const u32 at = tree.index_of(id);
        if (at == HierarchyModel::kInvalid) return;
        for (const u32 child : tree.children(at)) self(self, doc.actors[child].id);
    };
    for (ActorId id : roots) visit(visit, id);

    std::vector<u64> copied_nodeids;
    copied_nodeids.reserve(order.size());
    persist::CopiedShapes shapes(doc);
    for (ActorId id : order) {
        Result<persist::ActorTemplate> made = persist::template_from_actor(doc, id);
        if (!made.has_value()) return Status(diagnostics_of(made));
        const model::Actor& actor = *editor.actor(id);
        Result<std::optional<model::SceneNode>> node = shapes.node_of(actor);
        if (!node.has_value()) return Status(diagnostics_of(node));
        made.value().scene_node = std::move(node.value());
        copied_nodeids.push_back(static_cast<u64>(actor.nodeid));
        ActorClipboard::Entry entry{std::move(made.value()), actor.transform, std::nullopt, false};
        if (actor.parent) {
            if (const auto p = index_of.find(static_cast<u32>(*actor.parent)); p != index_of.end()) entry.parent = p->second;
        }
        const u32  at = tree.index_of(id);
        const bool has_children = at != HierarchyModel::kInvalid && !tree.children(at).empty();
        const ActorKind kind = actor_kind_of(actor, has_children);
        entry.model = actor_model_asset(actor);
        entry.data_only = (kind == ActorKind::Point || kind == ActorKind::Group) && entry.model == 0;
        entry.group = kind == ActorKind::Group && entry.model == 0;
        entry.originals = {id};
        copied.entries.push_back(std::move(entry));
    }
    copied.origins = persist::origins_keyed_on(doc, copied_nodeids);
    for (const LightId id : lights_with(order, selection_.lights())) {
        const model::SceneLight& light = *editor.light(id);
        const Result<Trs>        world = model::light_world_pose(doc, light);
        if (!world.has_value()) return Status(diagnostics_of(world));
        const auto owner = light.attached_to ? index_of.find(static_cast<u32>(*light.attached_to)) : index_of.end();
        copied.lights.push_back({light, world.value(), owner != index_of.end() ? std::optional(owner->second) : std::nullopt});
    }
    copied.piece = std::make_shared<const OwnPiece>(take_piece(*this, selection_.actors(), selection_.lights()));
    clipboard_ = std::move(copied);
    publish_clipboard();
    return {};
}

ClipboardPayload EditorController::payload_of(const ActorClipboard& copied) const {
    ClipboardPayload payload;
    payload.format = kClipboardFormat;
    payload.build = std::string(clipboard_build_name());
    payload.copy_id = own_copy_id_;
    payload.level = copied.level;
    for (const ActorClipboard::Entry& entry : copied.entries) {
        ClipboardPayload::Entry out;
        out.name = entry.actor.name;
        out.kind = entry.model != 0 ? ClipboardPayload::Kind::Model : entry.group ? ClipboardPayload::Kind::Group : ClipboardPayload::Kind::Other;
        out.model = entry.model;
        out.world = entry.world;
        out.parent = entry.parent;
        if (session_.is_open()) out.marks = marks_reaching(document(), entry.model);
        payload.entries.push_back(std::move(out));
    }
    return payload;
}

void EditorController::publish_clipboard() {
    const ClipboardTransport& system = clipboard_transport();
    lights_copied_over_.reset();
    if (clipboard_.entries.empty()) {   // lights alone stay in this editor, and win over what the system clipboard holds now
        if (!clipboard_.lights.empty() && system.sequence) lights_copied_over_ = system.sequence();
        return;
    }
    if (!system.write) return;
    const u64 now = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
    own_copy_id_ = ((now * 0x9E3779B97F4A7C15ull) ^ (static_cast<u64>(reinterpret_cast<std::uintptr_t>(this)) << 1) ^ ++paste_serial_) | 1;
    const ClipboardPayload payload = payload_of(clipboard_);
    system.write(shell::ClipboardData::written([&](std::ostream& out) { encode_clipboard_payload(out, payload); }));
    if (clipboard_.piece) keep_copied_piece(clipboard_.piece, own_copy_id_);
}

bool EditorController::can_paste() const {
    if (!session_.is_open()) return false;
    if (!clipboard_.entries.empty() || !clipboard_.lights.empty()) return true;
    const ClipboardTransport& system = clipboard_transport();
    if (!system.read || !system.sequence) return false;
    if (const u64 seen = system.sequence(); seen != system_clipboard_seen_) {
        system_clipboard_seen_ = seen;
        ClipboardPayload payload;
        const std::optional<std::string> text = system.read();
        system_clipboard_pastes_ = text && decode_clipboard_payload(*text, payload) != PayloadRead::NotOurs;
    }
    return system_clipboard_pastes_;
}

Status EditorController::cut_selection() {
    if (!session_.is_open() || (selection_.empty() && selection_.lights().empty())) return {};
    if (!ops_.remove) return refuse("UI.EDIT.UNAVAILABLE", "Delete is not available in this build.");
    const Result<std::vector<ActorId>> cut_actors = persist::duplicated_actors(document(), selection_.actors());
    if (!cut_actors.has_value()) return Status(diagnostics_of(cut_actors));
    const std::vector<LightId> cut_lights = lights_with(cut_actors.value(), selection_.lights());
    for (const LightId id : cut_lights) {
        if (!visibility_.locked_lights.contains(static_cast<u32>(id))) continue;
        return refuse("UI.CUT.LOCKED_LIGHT", "The light " + session_.commands().editor().light(id)->name + " moves with this and is locked, so nothing was cut. Unlock it first.");
    }
    ActorClipboard previous = clipboard_;
    Status copied = copy_selection();
    if (!copied.ok()) return copied;
    const std::vector<LightId> selected_lights = std::exchange(selection_.lights_, cut_lights);
    Status deleted = delete_picked(true);
    if (!deleted.ok()) {
        selection_.lights_ = selected_lights;
        clipboard_ = std::move(previous);   // nothing was cut, so the last copy stays
        publish_clipboard();
    }
    return deleted;
}

Status EditorController::paste() {
    ClipboardPayload other;
    bool             from_other = false;
    const ClipboardTransport& system = clipboard_transport();
    const bool newest_are_lights = lights_copied_over_ && system.sequence && system.sequence() == *lights_copied_over_;
    if (system.read && !newest_are_lights) {
        if (const std::optional<std::string> text = system.read()) {
            switch (decode_clipboard_payload(*text, other)) {
                case PayloadRead::Ok: from_other = other.copy_id != own_copy_id_; break;
                case PayloadRead::Newer:
                    return refuse("UI.PASTE.NEWER_BUILD",
                                  "These objects were copied in a newer EchoConstruct (" + (other.build.empty() ? std::string("a later build") : other.build)
                                      + "). Update this editor to paste them here, or copy them again in this one.");
                case PayloadRead::Damaged:
                    return refuse("UI.PASTE.UNREADABLE", "The objects on the clipboard were cut short on the way, so nothing was pasted. Copy them again.");
                case PayloadRead::NotOurs: break;   // another app's text: Paste uses this editor's own copy
            }
        }
    }
    if (!from_other && clipboard_.entries.empty() && clipboard_.lights.empty()) return {};
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (from_other) {
        // Written by the editor it was copied in; without it, only what the game's files hold can come across.
        const Result<OwnPiece> piece = read_piece(copied_piece_dir(other.copy_id));
        return piece.has_value() ? paste_piece(piece.value()) : paste_from_other_project(other);
    }
    if (clipboard_.piece && clipboard_.document != generation_) return paste_piece(*clipboard_.piece);
    if (clipboard_.level == session_.settings().level_name) return paste_copies(clipboard_);
    // Into another level, each copy that draws a model takes the rows and tables of that level's Content
    // entry for the model, exactly as placing it from the Content browser would.
    ActorClipboard borrowed = clipboard_;
    std::size_t    brought = 0;
    std::size_t    stranded = 0;
    std::string    stranded_why;   // the first stranded copy's reason, so the refusal names it
    for (ActorClipboard::Entry& entry : borrowed.entries) {
        if (entry.data_only) continue;
        Result<persist::ActorTemplate> stock = ops_.stock_template && entry.model != 0
                                                   ? ops_.stock_template(borrowed.level, entry.model)
                                                   : Result<persist::ActorTemplate>(std::vector<Diagnostic>{});
        if (!stock.has_value()) {
            const auto indexing = std::ranges::find_if(stock.diagnostics(), [](const Diagnostic& d) { return d.code == "CB.STOCK.INDEXING"; });
            if (indexing != stock.diagnostics().end()) return refuse("UI.PASTE.CONTENT_PENDING", indexing->message);
            if (stranded_why.empty() && !stock.diagnostics().empty()) stranded_why = stock.diagnostics().front().message;
            ++stranded;
            continue;
        }
        if (stock.value().closure) entry.actor.closure = std::move(stock.value().closure);
        for (model::Resource& state : stock.value().table_states) entry.actor.table_states.push_back(std::move(state));
        ++brought;
    }
    if (stranded != 0) {
        return refuse("UI.PASTE.OTHER_LEVEL",
                      std::to_string(stranded) + " of the " + std::to_string(borrowed.entries.size()) + " copied objects draw a model "
                          "that only " + borrowed.level + "'s project has (an imported model), so it cannot come along. Import "
                          "that model into this map too and place it from Content, or copy only the other objects."
                          + (stranded_why.empty() ? std::string() : " (" + stranded_why + ")"));
    }
    Status status = paste_copies(borrowed);
    if (status.ok() && brought != 0) {
        status.add(Diagnostic{Severity::Info, "UI.PASTE.BROUGHT_IN",
                              "Brought the models of " + std::to_string(brought) + " pasted objects in from " + borrowed.level + ".",
                              {}, {}});
    }
    return status;
}

Status EditorController::paste_copies(ActorClipboard& clipboard) {
    if (!ops_.add_template || !ops_.reparent) return refuse("UI.EDIT.UNAVAILABLE", "Paste is not available in this build.");
    const bool        same_level = clipboard.level == session_.settings().level_name;
    const std::size_t lights_before = document().lights.size();
    const auto        paste_lights = [&](std::span<const ActorId> placed, CommandId key) {
        if (clipboard.lights.empty()) return Status{};
        Result<persist::AuthoredCommand> lights = author_pasted_lights(clipboard, placed);
        if (lights.has_value()) lights.value().command = std::make_unique<GroupedStep>(std::move(lights.value().command), key, "Paste");
        return apply_authored(std::move(lights), "paste");
    };
    // A light that only came along with its object is not picked.
    const auto select_pasted = [&] {
        const std::vector<ActorId> actors(selection_.actors().begin(), selection_.actors().end());
        std::vector<LightId>       lights;
        for (std::size_t i = 0; i < clipboard.lights.size() && lights_before + i < document().lights.size(); ++i) {
            if (!clipboard.lights[i].owner) lights.push_back(document().lights[lights_before + i].id);
        }
        if (!lights.empty()) select_box(actors, lights, SelectMode::Replace);
    };
    if (clipboard.entries.empty()) {
        const Status pasted = paste_lights({}, CommandId{0x8000'0000'0000'0000ull | ++paste_serial_});
        if (!pasted.ok()) return pasted;
        selection_.clear();
        select_pasted();
        return pasted;
    }
    std::vector<const persist::ActorTemplate*> templates;
    std::vector<std::optional<std::size_t>> parents;
    for (const ActorClipboard::Entry& entry : clipboard.entries) {
        templates.push_back(&entry.actor);
        parents.push_back(entry.parent);
    }
    std::optional<BatchScope> step;
    if (!session_.agent_group_open()) step.emplace(*this, "Paste", false);
    std::vector<ActorId> made;
    const auto           finish = [&](std::span<const ActorId> placed, CommandId key) {
        made.assign(placed.begin(), placed.end());
        return paste_lights(placed, key);
    };
    Status pasted = place_linked(templates, [&](std::size_t i) {
        persist::ActorTemplate copy = clipboard.entries[i].actor;
        copy.from_this_level = same_level;
        return ops_.add_template(document(), copy, clipboard.entries[i].world);
    }, parents, "Paste", clipboard.source, finish,
       detail::g_paste_origins_mutant == detail::PasteOriginsMutant::Unmarked ? std::span<const model::FeatureOrigin>() : clipboard.origins);
    if (!pasted.ok()) return pasted;
    if (clipboard.document == generation_) {
        ObjectCopies copies;
        for (std::size_t i = 0; i < made.size(); ++i) {
            for (const ActorId original : clipboard.entries[i].originals) {
                copies.originals.push_back(original);
                copies.actors.push_back(made[i]);
            }
        }
        const std::vector<ActorId> picked(selection_.actors().begin(), selection_.actors().end());
        const Status scripts = give_own_scripts(std::span(&copies, 1), "Paste");
        if (!scripts.ok()) return scripts;
        select(picked, SelectMode::Replace);   // a pasted door's new zone took the selection
        for (const Diagnostic& d : scripts.diagnostics()) pasted.add(d);
        const model::DocumentEditor& editor = session_.commands().editor();
        for (std::size_t i = 0; i < made.size(); ++i) {
            std::vector<ActorId>& originals = clipboard.entries[i].originals;
            if (std::ranges::none_of(originals, [&](ActorId id) { return editor.actor(id) != nullptr; })) originals.push_back(made[i]);
        }
    }
    if (step) step->commit();
    select_pasted();
    return pasted;
}

Status EditorController::paste_piece(const OwnPiece& piece) {
    const Status placed = place_piece(piece, std::nullopt, "Paste");
    if (!placed.ok()) return placed;
    std::string text = "Pasted here with everything of yours that it uses. Undo takes it all out.";
    if (!piece.left_out.empty()) {
        text = "Pasted, but this stayed behind: ";
        for (std::size_t i = 0; i < piece.left_out.size(); ++i) text += (i == 0 ? "" : "; ") + piece.left_out[i];
        text += ".";
    }
    // First, because the first note is the one the user is shown.
    std::vector<Diagnostic> notes{{Severity::Info, "UI.PASTE.OTHER_PROJECT", std::move(text), {}, {}}};
    notes.insert(notes.end(), placed.diagnostics().begin(), placed.diagnostics().end());
    return Status(std::move(notes));
}

// Rebuilt from this computer's game files: a model by its stock key, a group as a bare parent. What only the other
// project has (an imported model, a point's or volume's own settings) stays there and is named.
Status EditorController::paste_from_other_project(const ClipboardPayload& payload) {
    if (cross_paste_refuse_mutant()) return refuse("UI.PASTE.OTHER_PROJECT", "Objects copied in another project cannot be pasted here.");
    if (!ops_.add_template || !ops_.reparent) return refuse("UI.EDIT.UNAVAILABLE", "Paste is not available in this build.");
    std::vector<persist::ActorTemplate>      made;
    std::vector<Transform>                   worlds;
    std::vector<std::optional<std::size_t>>  parents;
    std::vector<std::optional<std::size_t>>  made_of(payload.entries.size());
    std::vector<std::string>                 left, rebuilt_from_original;
    for (std::size_t i = 0; i < payload.entries.size(); ++i) {
        const ClipboardPayload::Entry& entry = payload.entries[i];
        Result<persist::ActorTemplate> rebuilt(std::vector<Diagnostic>{});
        if (entry.kind == ClipboardPayload::Kind::Model && ops_.stock_template) {
            // A model that is itself a copy comes in as the game's original it was made from.
            u64 key = entry.model;
            for (const model::DerivedMark& mark : entry.marks) {
                if (static_cast<u64>(mark.name) == entry.model) key = mark.stock_name;
            }
            rebuilt = ops_.stock_template(payload.level, key);
            if (!rebuilt.has_value()) {
                const auto indexing = std::ranges::find_if(rebuilt.diagnostics(), [](const Diagnostic& d) { return d.code == "CB.STOCK.INDEXING"; });
                if (indexing != rebuilt.diagnostics().end()) return refuse("UI.PASTE.CONTENT_PENDING", indexing->message);
            }
        } else if (entry.kind == ClipboardPayload::Kind::Group) {
            rebuilt = bare_actor_template(document(), entry.name);
        }
        if (!rebuilt.has_value()) {
            left.push_back(entry.name);
            continue;
        }
        persist::ActorTemplate tmpl = std::move(rebuilt.value());
        if (!entry.name.empty()) tmpl.name = entry.name;
        tmpl.from_this_level = false;
        std::optional<std::size_t> parent = entry.parent;
        while (parent && !made_of[*parent]) parent = payload.entries[*parent].parent;   // a left-behind parent's child goes to its grandparent
        parents.push_back(parent ? made_of[*parent] : std::nullopt);
        made_of[i] = made.size();
        if (!entry.marks.empty()) rebuilt_from_original.push_back(entry.name);
        made.push_back(std::move(tmpl));
        worlds.push_back(entry.world);
    }
    const std::string from = payload.level.empty() ? std::string("the other project") : payload.level + "'s project";
    if (made.empty()) {
        return refuse("UI.PASTE.OTHER_PROJECT_NONE",
                      "Nothing could come across: " + name_list(left) + " only exist in " + from + " (an imported model, or a point's "
                          "or volume's own settings). Import the model here, or place the object from Content or Add.");
    }
    std::vector<const persist::ActorTemplate*> templates;
    for (const persist::ActorTemplate& t : made) templates.push_back(&t);
    Status status = place_linked(templates, [&](std::size_t i) { return ops_.add_template(document(), made[i], worlds[i]); }, parents,
                                 "Paste", persist::SourceLevel{});
    if (!status.ok()) return status;
    status.add(Diagnostic{Severity::Info, "UI.PASTE.OTHER_PROJECT",
                          "Pasted " + std::to_string(made.size()) + (made.size() == 1 ? " object" : " objects") + " copied in " + from
                              + ", rebuilt from this computer's game files. Undo takes them out.",
                          {}, {}});
    if (!left.empty()) {
        status.add(Diagnostic{Severity::Info, "UI.PASTE.LEFT_BEHIND",
                              "Left in " + from + ", since only it has them: " + name_list(left)
                                  + ". Import their models here, or place them from Content or Add.",
                              {}, {}});
    }
    if (!rebuilt_from_original.empty()) {
        status.add(Diagnostic{Severity::Info, "UI.PASTE.COPIES_STAY",
                              name_list(rebuilt_from_original) + " used your own copies of game assets (Duplicate asset). They came in "
                                  "with the game's originals; the copies, and your changes to them, stay in " + from + ".",
                              {}, {}});
    }
    return status;
}

std::string EditorController::edit_map_name(bool own) {
    if (own ? !session_.map_name().empty() : !session_.export_map_name().empty()) {
        return own ? session_.map_name() : session_.export_map_name();
    }
    bool defaulted = false;
    std::string name = session_.commit_map_name(defaulted);
    if (defaulted) {
        issues_.push_back({Severity::Info, "UI.MAP_NAME.DEFAULTED",
                           "This map had no name of its own, so it is now called " + name
                               + "; change it in Map settings > General.", {}});
    }
    return name;
}

Status EditorController::place_template(const persist::ActorTemplate& tmpl, const Transform& at,
                                        const persist::SourceLevel& source, const std::string& label) {
    if (!ops_.add_template) return refuse("UI.EDIT.UNAVAILABLE", "Placing a template is not available in this build.");
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const persist::ActorTemplate* const templates[] = {&tmpl};
    const std::optional<std::size_t>    parents[] = {std::nullopt};
    return place_linked(templates, [&](std::size_t) { return ops_.add_template(document(), tmpl, at); }, parents, label,
                        source);
}

Status EditorController::place_linked(std::span<const persist::ActorTemplate* const> templates,
                                      const std::function<Result<persist::AuthoredCommand>(std::size_t)>& add_one,
                                      std::span<const std::optional<std::size_t>> parents, const std::string& label,
                                      const persist::SourceLevel& source,
                                      const std::function<Status(std::span<const ActorId>, CommandId)>& finish,
                                      std::span<const model::FeatureOrigin> carried_from) {
    // Top bit set: E1's and the field edits' keys are hashes of what they edit, never tagged this way.
    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const auto grouped = [key, &label](Result<persist::AuthoredCommand> authored) {
        if (authored.has_value()) {
            authored.value().command = std::make_unique<GroupedStep>(std::move(authored.value().command), key, label);
        }
        return authored;
    };
    std::string what = label;
    std::transform(what.begin(), what.end(), what.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::size_t count = templates.size();
    std::vector<ActorId> placed;
    Status status;
    {   // Published before they are linked: that names them for the notes linking makes.
        const PublishOnce once(hold_publish_, [this] { publish_changes(); });
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t before = document().actors.size();
            Status added = apply_authored(grouped(add_one(i)), what);
            if (!added.ok() || document().actors.size() != before + 1) {
                for (const Diagnostic& d : added.diagnostics()) status.add(d);
                if (status.ok()) status.add({Severity::Blocking, "UI.PASTE.FAILED", "The copy could not be placed.", {}, {}});
                break;
            }
            placed.push_back(document().actors.back().id);   // a new object goes last
        }
        for (std::size_t i = 0; placed.size() == count && i < count; ++i) {
            if (!parents[i]) continue;
            const Status parented = apply_authored(grouped(ops_.reparent(document(), std::span<const ActorId>(&placed[i], 1),
                                                                         placed[*parents[i]])), what);
            for (const Diagnostic& d : parented.diagnostics()) status.add(d);
        }
    }
    if (placed.size() == count) {
        std::vector<persist::PlacedCopy> copies;
        for (std::size_t i = 0; i < count; ++i) copies.push_back({placed[i], templates[i]});
        if (status.ok()) {
            const Status linked = link_copies(copies, source, key, label, carried_from);
            for (const Diagnostic& d : linked.diagnostics()) status.add(d);
        }
        if (status.ok() && finish) {
            const Status finished = finish(placed, key);
            for (const Diagnostic& d : finished.diagnostics()) status.add(d);
        }
        // Placed whole or not at all: a copy left unparented or unlinked would also lack its carried records.
        if (!status.ok() && detail::g_paste_origins_mutant != detail::PasteOriginsMutant::KeepsUnlinked) undo();
    } else if (!placed.empty()) {
        // A partial placement is not what anyone asked for: take the placed actors back out.
        undo();
    }
    if (status.ok()) {
        std::vector<ActorId> roots;
        for (std::size_t i = 0; i < placed.size(); ++i) {
            if (!parents[i]) roots.push_back(placed[i]);
        }
        select(roots, SelectMode::Replace);
    }
    return status;
}

namespace {
const CsNameHash kNetPhysicsSystem = codecs::system_of_type("CR15NetPhysicsCRWin10");

const model::ComponentInstance* net_physics_of(const model::Actor& actor) {
    const auto at = std::ranges::find(actor.components, kNetPhysicsSystem, &model::ComponentInstance::system);
    return at != actor.components.end() ? &*at : nullptr;
}
}  // namespace

Status EditorController::loose_refusal(ActorId id) const {
    if (!session_.is_open()) return refusal("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Actor* actor = model::find_actor(document(), id);
    if (actor == nullptr) return refusal("UI.EDIT.NO_ACTOR", "The object is no longer in the level.");
    if (model::physics::has_body(*actor)) return {};
    if (imported_static_model(document(), *actor) || imported_movable_model(document(), *actor)) return {};
    return refusal("UI.LOOSE.FIXED", "\"" + shown_object_name(*actor) + "\" is one of the game's fixed pieces and can't come loose. "
                                     "Use a shape or model of your own, or a loose object from the Library.");
}

// The object moves as its body does, the same for everyone. Steps under `key`.
Status EditorController::make_loose(ActorId id, const persist::ActorTemplate& donor, CommandId key, const std::string& label) {
    const model::Actor* actor = model::find_actor(document(), id);
    if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "The object is no longer in the level.");
    Status status;
    const auto step = [&](Result<persist::AuthoredCommand> authored) {
        if (!status.ok()) return;
        const Status one = apply_grouped(std::move(authored), key, label, "make loose");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
    };
    if (!model::physics::has_body(*actor)) {
        MovableRows rows;
        if (Status refused = movable_rows(document(), *actor, rows); !refused.ok()) return refused;
        step(change_rows(document(), id, std::move(rows), label));
        if (!status.ok()) return status;
        actor = model::find_actor(document(), id);
    }
    if (net_physics_of(*actor) == nullptr) step(persist::author_add_rows(document(), id, donor, std::span(&kNetPhysicsSystem, 1), label));
    return status;
}

Status EditorController::set_grabbable(std::span<const ActorId> ids, bool on) { return set_loose_parts(ids, on, true); }
Status EditorController::set_moves_when_hit(std::span<const ActorId> ids, bool on) { return set_loose_parts(ids, on, false); }

Status EditorController::set_loose_parts(std::span<const ActorId> ids, bool on, bool grab) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::vector<ActorId> changing;
    for (ActorId id : ids) {
        const model::Actor* a = session_.commands().editor().actor(id);
        if (a == nullptr || (grab ? model::physics::is_grabbable(*a) : model::physics::is_networked(*a)) == on) continue;
        if (on) {
            if (const Status refused = loose_refusal(id); !refused.ok()) return refuse(refused.diagnostics().front().code, refused.diagnostics().front().message);
        } else if (!grab && model::physics::is_grabbable(*a)) {
            return refuse("UI.LOOSE.HELD", "Players can pick \"" + shown_object_name(*a) + "\" up, so it moves. Turn that off first.");
        }
        changing.push_back(id);
    }
    if (changing.empty()) return Status();
    const std::vector<ActorId> kept(selection_.actors().begin(), selection_.actors().end());
    // Each object is authored against the level the previous one left, so two objects gaining one
    // table never both create it; the steps share one undo entry.
    const CommandId key{0x8000'0000'0000'0000ull | ++paste_serial_};
    const std::string label = grab ? (on ? "Players can pick it up" : "Players can't pick it up") : (on ? "Moves when hit" : "Stays put when hit");
    const std::size_t depth = session_.commands().undo_depth();
    const auto        take_back = [&](Status failed) {
        if (session_.commands().undo_depth() != depth) undo();
        return failed;
    };
    // On runs in the reverse order of off, so objects turned off together and back on together each
    // find their rows' slots and tables as they left them.
    if (on) std::reverse(changing.begin(), changing.end());
    std::optional<PublishOnce> once(std::in_place, hold_publish_, [this] { publish_changes(); });
    for (std::size_t i = 0; i < changing.size(); ++i) {
        std::optional<persist::ActorTemplate> donor;
        const model::Actor* actor = session_.commands().editor().actor(changing[i]);
        if (on && actor != nullptr && (!persist::has_parked_grab_rows(*actor) || !model::physics::is_networked(*actor))) {
            if (!ops_.grab_donor) return take_back(refuse("UI.EDIT.UNAVAILABLE", "Making an object grabbable is not available in this build."));
            Result<persist::ActorTemplate> found = ops_.grab_donor(*actor);
            if (!found.has_value()) return take_back(Status(std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end())));
            donor = std::move(found.value());
            if (Status loose = make_loose(changing[i], *donor, key, label); !loose.ok()) return take_back(loose);
        }
        const auto drop_network_part = [&]() -> Status {
            const model::Actor* now = model::find_actor(document(), changing[i]);
            const model::ComponentInstance* net = now != nullptr ? net_physics_of(*now) : nullptr;
            if (net == nullptr) return {};
            return apply_grouped(persist::author_remove_component(document(), changing[i], net->system, net->instance_name, label), key, label, "make loose");
        };
        if (!grab) {
            if (!on)
                if (Status dropped = drop_network_part(); !dropped.ok()) return take_back(dropped);
            continue;
        }
        Result<persist::AuthoredCommand> authored =
            persist::author_set_grabbable(document(), changing[i], on, donor ? &*donor : nullptr);
        if (authored.has_value()) {
            authored.value().command = std::make_unique<GroupedStep>(std::move(authored.value().command), key, label);
        }
        Status applied = apply_authored(std::move(authored), "grabbable");
        if (!applied.ok()) return take_back(applied);
        // A game object was loose before; one of the user's own came loose for the hands.
        if (!on && imported_movable_model(document(), *model::find_actor(document(), changing[i])))
            if (Status dropped = drop_network_part(); !dropped.ok()) return take_back(dropped);
    }
    once.reset();
    select(kept, SelectMode::Replace);
    return Status();
}

bool EditorController::undo() {
    if (!session_.is_open()) return false;
    if (edit_locked()) {
        refuse_locked();
        return false;
    }
    end_light_edit();
    end_material_edit();
    cancel_transform_preview();
    const SideEdit side = next_side_edit(false);
    if (side == SideEdit::Rule) {
        if (rule_undo_.back().joins_doc_step) {
            if (!session_.undo()) return false;
            publish_changes();
        }
        RuleEdit edit = std::move(rule_undo_.back());
        rule_undo_.pop_back();
        if (edit.mode) {
            edit.mode->open = false;
            put_mode(edit.mode->before, edit.mode->rules_before);
        } else {
            put_rule(edit.key, edit.before);
        }
        for (std::size_t i = edit.names.size(); i-- > 0;) put_labels(edit.names[i], false);
        rule_redo_.push_back(std::move(edit));
        return true;
    }
    if (side == SideEdit::Label) {
        if (label_undo_.back().joins_doc_step) {
            if (!session_.undo()) return false;
            publish_changes();
        }
        LabelEdit edit = std::move(label_undo_.back());
        label_undo_.pop_back();
        put_labels(edit, false);
        label_redo_.push_back(std::move(edit));
        return true;
    }
    if (!session_.undo()) return false;
    publish_changes();
    return true;
}

bool EditorController::redo() {
    if (!session_.is_open()) return false;
    if (edit_locked()) {
        refuse_locked();
        return false;
    }
    end_light_edit();
    end_material_edit();
    cancel_transform_preview();
    const SideEdit side = next_side_edit(true);
    if (side == SideEdit::Rule) {
        RuleEdit edit = std::move(rule_redo_.back());
        rule_redo_.pop_back();
        if (edit.mode) {
            put_mode(edit.mode->after, edit.mode->rules_after);
        } else {
            put_rule(edit.key, edit.after);
        }
        for (const LabelEdit& names : edit.names) put_labels(names, true);
        rule_undo_.push_back(std::move(edit));
        return true;
    }
    if (side == SideEdit::Label) {
        LabelEdit edit = std::move(label_redo_.back());
        label_redo_.pop_back();
        put_labels(edit, true);
        label_undo_.push_back(std::move(edit));
        return true;
    }
    if (!session_.redo()) return false;
    publish_changes();
    if (!rule_redo_.empty() && rule_redo_.back().joins_doc_step && rule_redo_.back().doc_depth == session_.commands().undo_depth()) {
        RuleEdit edit = std::move(rule_redo_.back());
        rule_redo_.pop_back();
        put_mode(edit.mode->after, edit.mode->rules_after);
        for (const LabelEdit& names : edit.names) put_labels(names, true);
        rule_undo_.push_back(std::move(edit));
    }
    if (!label_redo_.empty() && label_redo_.back().joins_doc_step && label_redo_.back().doc_depth == session_.commands().undo_depth()) {
        LabelEdit edit = std::move(label_redo_.back());
        label_redo_.pop_back();
        put_labels(edit, true);
        label_undo_.push_back(std::move(edit));
    }
    return true;
}

Status EditorController::rename_actor(ActorId id, std::string_view typed) {
    const std::pair<ActorId, std::string> one{id, std::string(typed)};
    return rename_actors(std::span(&one, 1), "Rename");
}

Status EditorController::name_added_actor(ActorId id, std::string_view label) {
    const std::size_t steps = label_undo_.size();
    Status named = rename_actor(id, label);
    if (label_undo_.size() == steps) return named;
    LabelEdit& edit = label_undo_.back();
    edit.joins_doc_step = edit.doc_depth > 0;
    if (edit.joins_doc_step) edit.label = session_.undo_label();
    return named;
}

Status EditorController::rename_actors(std::span<const std::pair<ActorId, std::string>> renames, std::string label) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (edit_locked()) return refuse_locked();
    LabelEdit edit;
    edit.label = std::move(label);
    // Names as this batch leaves them, so an object named twice records its in-batch name as `before`.
    std::unordered_map<u64, std::string> pending;
    for (const auto& [id, typed] : renames) {
        const model::Actor* actor = session_.commands().editor().actor(id);
        if (actor == nullptr) return refuse("UI.EDIT.NO_ACTOR", "The object to rename no longer exists.");
        const u64 nodeid = static_cast<u64>(actor->nodeid);
        std::string before;
        if (const auto staged = pending.find(nodeid); staged != pending.end()) {
            before = staged->second;
        } else if (const auto current = labels_.find(nodeid); current != labels_.end()) {
            before = current->second;
        }
        std::string after = clean_label(typed);
        if (after == before) continue;
        pending[nodeid] = after;
        edit.changes.push_back({nodeid, std::move(before), std::move(after)});
    }
    if (edit.changes.empty()) return {};
    edit.doc_depth = session_.commands().undo_depth();
    edit.serial    = ++side_serial_;
    put_labels(edit, true);
    label_undo_.push_back(std::move(edit));
    label_redo_.clear();
    rule_redo_.clear();
    return {};
}

Status EditorController::push_side_edit(std::string label, std::function<void(bool after)> put, bool joins_doc_step) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (edit_locked()) return refuse_locked();
    LabelEdit edit;
    edit.doc_depth = session_.commands().undo_depth();
    edit.joins_doc_step = joins_doc_step && edit.doc_depth > 0;
    edit.label = edit.joins_doc_step ? session_.undo_label() : std::move(label);
    edit.serial = ++side_serial_;
    edit.put = std::move(put);
    put_labels(edit, true);
    label_undo_.push_back(std::move(edit));
    label_redo_.clear();
    rule_redo_.clear();
    return {};
}

void EditorController::put_labels(const LabelEdit& edit, bool after) {
    if (edit.put) {
        edit.put(after);
        session_.seal_history();   // the next edit is a step of its own
        return;
    }
    if (edit.changes.size() == 1) {
        const LabelChange& change = edit.changes.front();
        set_label(change.nodeid, after ? change.after : change.before);
        return;
    }
    const auto put = [&](const LabelChange& change) {
        const std::string& label = after ? change.after : change.before;
        if (label.empty()) {
            labels_.erase(change.nodeid);
        } else {
            labels_[change.nodeid] = label;
        }
    };
    if (after) {
        for (const LabelChange& change : edit.changes) put(change);
    } else {
        for (auto it = edit.changes.rbegin(); it != edit.changes.rend(); ++it) put(*it);
    }
    ++label_revision_;
    ++counters_.side_edits;
    session_.seal_history();
    // One delta batch for the lot: publish_label_change scans the actors per name, quadratic for a batch rename.
    std::unordered_set<u64> renamed;
    for (const LabelChange& change : edit.changes) renamed.insert(change.nodeid);
    std::vector<SceneDelta> deltas;
    for (const model::Actor& actor : document().actors) {
        if (renamed.contains(static_cast<u64>(actor.nodeid))) deltas.push_back(SceneDelta{DeltaKind::ComponentChanged, actor.id, {}});
    }
    if (deltas.empty()) return;
    validator_.apply(document(), std::span<const SceneDelta>(deltas), validation_context(), model::synced_live_index(document()));
    ++counters_.delta_batches;
    counters_.deltas += deltas.size();
    for (const DeltaListener& listener : delta_listeners_) listener(std::span<const SceneDelta>(deltas));
}

std::vector<EditorController::HistoryStep> EditorController::history_steps() {
    std::vector<HistoryStep> steps;
    if (!session_.is_open()) return steps;
    struct Side {
        std::size_t doc_depth;
        u64         serial;
        const char* label;
        bool        agent;
    };
    const auto sides = [](const std::vector<LabelEdit>& labels, const std::vector<RuleEdit>& rules) {
        std::vector<Side> out;
        for (const LabelEdit& e : labels) {
            if (!e.joins_doc_step) out.push_back({e.doc_depth, e.serial, e.label.c_str(), false});
        }
        for (const RuleEdit& e : rules) {
            // Undone and redone with its document step, so that step's row stands for both.
            if (!e.joins_doc_step) out.push_back({e.doc_depth, e.serial, e.mode ? e.mode->label.c_str() : "Edit rules", e.agent});
        }
        std::sort(out.begin(), out.end(), [](const Side& a, const Side& b) {
            return a.doc_depth != b.doc_depth ? a.doc_depth < b.doc_depth : a.serial < b.serial;
        });
        return out;
    };
    // A side edit made at document depth d sits after the d-th group: undo() takes it before that group,
    // redo() takes it once the depth is back at d (next_side_edit).
    const std::vector<std::string> done = session_.undo_labels();
    const std::vector<bool>        done_agent = session_.undo_agent_marks();
    const std::vector<Side>        side_done = sides(label_undo_, rule_undo_);
    std::size_t                    next_side = 0;
    for (std::size_t depth = 0; depth <= done.size(); ++depth) {
        if (depth > 0) steps.push_back({done[depth - 1], true, done_agent[depth - 1]});
        for (; next_side < side_done.size() && side_done[next_side].doc_depth <= depth; ++next_side) {
            steps.push_back({side_done[next_side].label, true, side_done[next_side].agent});
        }
    }
    const std::vector<std::string> undone = session_.redo_labels();
    const std::vector<bool>        undone_agent = session_.redo_agent_marks();
    const std::vector<Side>        side_undone = sides(label_redo_, rule_redo_);
    next_side = 0;
    for (std::size_t depth = done.size(), next_group = 0;; ++depth) {
        for (; next_side < side_undone.size() && side_undone[next_side].doc_depth <= depth; ++next_side) {
            steps.push_back({side_undone[next_side].label, false, side_undone[next_side].agent});
        }
        if (next_group == undone.size()) break;
        steps.push_back({undone[next_group], false, undone_agent[next_group]});
        ++next_group;
    }
    return steps;
}

bool EditorController::jump_history(std::size_t done) {
    const std::vector<HistoryStep> steps = history_steps();
    std::size_t now = static_cast<std::size_t>(std::count_if(steps.begin(), steps.end(), [](const HistoryStep& h) { return h.done; }));
    done = std::min(done, steps.size());
    for (; now > done; --now) {
        if (!undo()) return false;
    }
    for (; now < done; ++now) {
        if (!redo()) return false;
    }
    return true;
}

EditorController::SideEdit EditorController::next_side_edit(bool redo) {
    const std::size_t depth = session_.commands().undo_depth();
    const std::vector<LabelEdit>& labels = redo ? label_redo_ : label_undo_;
    const std::vector<RuleEdit>&  rules = redo ? rule_redo_ : rule_undo_;
    const bool label = !labels.empty() && labels.back().doc_depth == depth;
    const bool rule = !rules.empty() && rules.back().doc_depth == depth;
    // Undo takes the newer of the two, redo the older.
    if (label && rule) return (rules.back().serial > labels.back().serial) != redo ? SideEdit::Rule : SideEdit::Label;
    return rule ? SideEdit::Rule : label ? SideEdit::Label : SideEdit::None;
}

void EditorController::put_rule(const model::rules::EditKey& key, const std::optional<std::string>& literal) {
    model::rules::Edits edits = session_.rule_edits();
    if (literal) {
        edits[key] = *literal;
    } else {
        edits.erase(key);
    }
    session_.set_rule_edits(std::move(edits));
    ++counters_.side_edits;
    session_.seal_history();
}

Status EditorController::set_rule(const StockRulesFile& stock, const std::string& path, double value) {
    namespace rules = model::rules;
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (edit_locked()) return refuse_locked();
    const rules::Field* field = rules::field_for(stock.file, path);
    Result<std::vector<rules::Value>> stock_values = rules::known_values(stock.file, stock.resource.body);
    const rules::Value* stock_value = nullptr;
    if (field != nullptr && stock_values.has_value()) {
        for (const rules::Value& v : stock_values.value()) {
            if (v.path == path) stock_value = &v;
        }
    }
    if (stock_value == nullptr) {
        return refuse("UI.RULES.NO_FIELD", "'" + path + "' is not a rule this map's " + stock.name + " file holds.");
    }
    Status status;
    // A number past the rule's range is set to the nearest one it allows, with a Warning, instead of refused.
    if (std::isfinite(value) && !detail::g_rules_range_refuses) {
        for (const Diagnostic& d : rules::check_value(*field, path, value)) {
            if (d.code != "RULES.RANGE") continue;
            const double whole = field->kind == rules::Kind::Int ? std::round(value) : value;
            const double nearest = std::clamp(whole, field->min, field->max);
            const std::string message = d.message + " It was set to "
                                        + rules::format_literal(*field, nearest, stock_value->literal) + ".";
            note_action({Severity::Warning, "RULES.RANGE.CLAMPED", message, {}});
            status.add(Diagnostic{Severity::Warning, "RULES.RANGE.CLAMPED", message, path, {}});
            value = nearest;
        }
    }
    for (const Diagnostic& d : rules::check_value(*field, path, value)) {
        note_action({d.severity, d.code, "The rule was not changed: " + d.message, {}});
        status.add(d);
    }
    if (!status.ok()) return status;

    const rules::EditKey key{stock.file, path};
    std::optional<std::string> after;
    if (value != stock_value->number) after = rules::format_literal(*field, value, stock_value->literal);
    const auto current = session_.rule_edits().find(key);
    const std::optional<std::string> before =
        current == session_.rule_edits().end() ? std::nullopt : std::optional<std::string>(current->second);
    if (before == after) return status;
    put_rule(key, after);
    rule_undo_.push_back({key, before, after, session_.commands().undo_depth(), ++side_serial_});
    rule_redo_.clear();
    label_redo_.clear();

    if (Result<std::string> body = effective_body(stock, session_.rule_edits()); body.has_value()) {
        for (const Diagnostic& d : rules::validate(stock.file, body.value())) {
            if (d.code == "RULES.RANGE") continue;
            issues_.push_back({Severity::Warning, d.code, d.message + " Export stays blocked until this is fixed.", {}});
        }
    }
    return status;
}

void EditorController::set_label(u64 nodeid, const std::string& label) {
    if (label.empty()) {
        labels_.erase(nodeid);
    } else {
        labels_[nodeid] = label;
    }
    ++label_revision_;
    ++counters_.side_edits;
    // A rename is not on the document stack; without the seal, a move after it would join the move
    // before it, and one Ctrl+Z would take both moves after undoing the rename.
    session_.seal_history();
    publish_label_change(nodeid);
}

// A display name is part of the actor's identity as the panels show it (scene_delta.hpp:
// ComponentChanged covers "name"), so listeners hear it the way they hear any other rename.
void EditorController::publish_label_change(u64 nodeid) {
    for (const model::Actor& actor : document().actors) {
        if (static_cast<u64>(actor.nodeid) != nodeid) continue;
        const SceneDelta delta{DeltaKind::ComponentChanged, actor.id, {}};
        validator_.apply(document(), std::span<const SceneDelta>(&delta, 1), validation_context(),
                         model::synced_live_index(document()));
        ++counters_.delta_batches;
        ++counters_.deltas;
        for (const DeltaListener& listener : delta_listeners_) listener(std::span<const SceneDelta>(&delta, 1));
        return;
    }
}

static std::optional<script::ScriptParamValue> setting_value(const script::ScriptParamValue& current, const std::string& literal) {
    using V = script::ScriptParamValue;
    if (literal == "true" || literal == "false") {
        if (!std::holds_alternative<bool>(current)) return std::nullopt;
        return V(std::in_place_type<bool>, literal == "true");
    }
    char* end = nullptr;
    const double number = std::strtod(literal.c_str(), &end);
    if (literal.empty() || end != literal.c_str() + literal.size() || !std::isfinite(number)) return std::nullopt;
    if (std::holds_alternative<f32>(current)) return V(std::in_place_type<f32>, static_cast<f32>(number));
    if (std::holds_alternative<i64>(current)) return V(std::in_place_type<i64>, static_cast<i64>(std::llround(number)));
    if (std::holds_alternative<bool>(current)) return V(std::in_place_type<bool>, number != 0.0);
    return std::nullopt;
}

std::vector<Diagnostic> EditorController::sync_mode_settings(bool write) {
    namespace md = model::mode;
    std::vector<Diagnostic> issues;
    const md::ModeSpec spec = session_.mode_spec();
    if (spec.kind != md::ModeKind::Custom || spec.rules_graph == 0 || spec.settings.empty()) return issues;
    const std::vector<md::SettingParam> params = md::setting_params(spec);

    const auto find_param = [](const script::ScriptInstanceView& view, u64 name) {
        return std::find_if(view.params.begin(), view.params.end(), [&](const script::ScriptParam& q) { return q.name == name || q.variable == name; });
    };
    const auto keep = [&](Result<persist::AuthoredCommand> made, std::vector<persist::AuthoredCommand>& parts) {
        if (made.has_value()) {
            parts.push_back(std::move(made.value()));
        } else {
            for (const Diagnostic& d : made.diagnostics()) issues.push_back(d);
        }
    };
    const auto apply_all = [&](std::vector<persist::AuthoredCommand> parts, const std::string& label) {
        if (parts.empty()) return;
        const Status done = apply_authored(ops_.compound ? ops_.compound(std::move(parts), label)
                                                         : persist::author_compound(std::move(parts), label),
                                           label);
        for (const Diagnostic& d : done.diagnostics()) issues.push_back(d);
    };
    const auto note = [&](std::string code, std::string message) {
        issues.push_back(Diagnostic{Severity::Warning, std::move(code), std::move(message), {}, {}});
    };

    if (write) {
        std::vector<persist::AuthoredCommand> adds;
        for (const script::ScriptInstanceView& view : script::script_instances_of(session_.document(), spec.rules_graph)) {
            for (const md::SettingParam& p : params) {
                const auto it = find_param(view, p.name_hash);
                if (it != view.params.end() && it->source == script::ScriptParam::Source::SchemaDefault && it->authorable) {
                    keep(script::author_add_param(session_.document(), view.host, view.instance, p.name_hash), adds);
                }
            }
        }
        apply_all(std::move(adds), "Add mode settings to the rules graph");
    }

    std::vector<persist::AuthoredCommand> sets;
    const std::vector<script::ScriptInstanceView> views = script::script_instances_of(session_.document(), spec.rules_graph);
    for (std::size_t i = 0; i < params.size(); ++i) {
        const md::SettingParam& p = params[i];
        const std::string& label = spec.settings[i].label;
        if (p.literal.empty()) continue;
        // Every instance shares the graph's schema, so one note per setting is enough.
        for (const script::ScriptInstanceView& view : views) {
            const auto it = find_param(view, p.name_hash);
            if (it == view.params.end()) {
                note("MODE.GRAPH.NO_VARIABLE", "The rules graph has no variable named '" + p.key + "', so '" + label
                                                   + "' does nothing yet. Add a variable with that name to the graph, or change the setting's variable.");
                break;
            }
            if (!it->authorable) {
                note("MODE.GRAPH.LOCKED", "'" + label + "' cannot be written to the graph's variable '" + p.key + "': " + it->why_not);
                break;
            }
            std::string literal;
            if (const auto text = p.literal.text_form()) literal = *text;
            const std::optional<script::ScriptParamValue> value = setting_value(it->value, literal);
            if (!value) {
                note("MODE.GRAPH.KIND", "'" + label + "' is " + literal + ", which the graph's variable '" + p.key
                                            + "' cannot hold. Change the setting's type to match the variable in the graph.");
                break;
            }
            if (write && it->source == script::ScriptParam::Source::Row && *value != it->value) {
                keep(script::author_set_param(session_.document(), view.host, view.instance, script::key_of(*it), *value), sets);
            }
        }
    }
    if (write) apply_all(std::move(sets), "Write mode settings to the rules graph");
    return issues;
}

Result<std::filesystem::path> EditorController::export_map(const ExportOptions& options) {
    if (!session_.is_open()) {
        return diagnostics_of(refuse("UI.EXPORT.NO_LEVEL", "Open a level or project before exporting."));
    }
    if (!builder_.export_map) {
        return diagnostics_of(refuse("UI.EXPORT.UNAVAILABLE", "Export is not available in this build."));
    }
    if (Status blocked = refuse_on_validation_errors("Export"); !blocked.ok()) return diagnostics_of(blocked);
    ExportOptions effective = options;
    {
        const std::vector<Diagnostic> unwritten = sync_mode_settings(true);
        const model::mode::ModeSpec spec = mode();
        const std::vector<Diagnostic> checks = mode_checks();
        Result<model::mode::ModeExport> plan =
            model::mode::export_mode(spec, combat_submode_keys(), family_gametype(spec.family));
        Status blocked;
        for (const Diagnostic& d : checks) {
            issues_.push_back({d.severity, d.code, d.message, {}});
            if (d.severity == Severity::Blocking) blocked.add(d);
        }
        for (const Diagnostic& d : unwritten) issues_.push_back({d.severity, d.code, d.message, {}});
        if (!blocked.ok() || !plan.has_value()) return diagnostics_of(blocked);
        if (effective.submode.empty()) effective.submode = plan.value().submode;
        if (effective.gametype.empty() && spec.kind == model::mode::ModeKind::Custom) effective.gametype = plan.value().gametypes.front();
    }
    Result<std::filesystem::path> written = builder_.export_map(session_, effective);
    for (const Diagnostic& d : written.diagnostics()) {
        if (d.severity != Severity::Info) issues_.push_back({d.severity, d.code, d.message, {}});
    }
    last_package_digest_.reset();
    if (written.has_value() && mode().kind == model::mode::ModeKind::Custom) {
        gamemode::ModeReportLine report = gamemode::mode_report_line(*this, written.value());
        last_package_digest_ = report.package_digest;
        note_action({Severity::Info, "MODE.EXPORT.REPORT", std::move(report.text), {}});
    }
    return written;
}

bool only_moves(std::span<const SceneDelta> deltas) noexcept {
    return !deltas.empty() && std::ranges::all_of(deltas, [](const SceneDelta& d) { return d.kind == DeltaKind::TransformChanged; });
}

// The frames of a material value's drag: nothing but materials changed, and which object wears what stays as it is.
static bool only_dragged_values(const EditorController& c, std::span<const SceneDelta> deltas) {
    return c.material_edit_open() && !deltas.empty() && std::ranges::all_of(deltas, [&](const SceneDelta& d) {
        const model::Resource* r = d.kind == DeltaKind::ResourceChanged ? model::find_resource(c.document(), d.resource) : nullptr;
        return r != nullptr && (r->kind == model::ResourceKind::Material || r->kind == model::ResourceKind::MaterialEdit);
    });
}

void EditorController::publish_changes() {
    perf::PhaseScope phase(perf::Phase::publish);
    ++counters_.publishes;
    std::vector<SceneDelta> deltas = session_.commands().take_deltas();
    const bool dragged_value = only_dragged_values(*this, deltas);
    if (dragged_value) content_change_held_ = true;
    else if (!only_moves(deltas)) ++content_revision_;
    if (session_.commands().take_looks_changed() || deltas.empty()) ++looks_revision_;
    if (deltas.empty()) return;
    ++edit_revision_;
    if (dragged_value) ++dragged_values_;
    // FWR-79: the hashes an edit brings take the next numbers here, O(edited actor). A transform-only edit (each frame
    // of a gizmo drag) numbers nothing and keeps the cached names.
    bool structure_edited = false;
    bool resources_edited = false;
    bool document_reset   = false;
    bool names_moved      = false;
    for (const SceneDelta& delta : deltas) {
        if (delta.kind == DeltaKind::TransformChanged) continue;
        structure_edited = true;
        // A light gizmo commit or an Inspector light drag records LightChanged with the shown name unchanged.
        const bool names_a_thing = delta.kind != DeltaKind::LightChanged || light_name_changed(delta.light)
                                   || perf::mutant("of6-light-pose-names");
        names_moved = names_moved || names_a_thing;
        resources_edited = resources_edited || delta.kind == DeltaKind::ResourceChanged;
        document_reset   = document_reset || delta.kind == DeltaKind::Reset;
        if (delta.kind == DeltaKind::ActorAdded || delta.kind == DeltaKind::ComponentChanged) {
            if (const auto* actor = session_.commands().editor().actor(delta.actor)) number_unnamed(session_.names(), *actor);
        }
    }
    if (document_reset) seed_light_names();
    if (names_moved) ++name_revision_;
    if (document_reset) number_unnamed(session_.names(), document());
    else if (resources_edited) number_unnamed_resources(session_.names(), document());
    if (structure_edited && !dragged_value) note_document_edited();

    bool selection_changed = false;
    bool reset = false;
    bool collision_changed = false;
    bool materials_renamed = false;
    for (const SceneDelta& delta : deltas) {
        materials_renamed = materials_renamed || renames_materials(delta);
        switch (delta.kind) {
        // A component edit re-images its actor (removed, then inserted under the same id): it stays selected, but
        // its row may have moved, so listeners re-read the selection either way.
        case DeltaKind::ActorRemoved:
            if (selection_.contains(delta.actor)) {
                if (session_.commands().editor().actor(delta.actor) == nullptr) selection_.erase(delta.actor);
                selection_changed = true;
            }
            break;
        case DeltaKind::Reset:
            ++scene_revision_;
            reset = true;
            collision_changed = true;
            break;
        case DeltaKind::ResourceChanged:
            if (!dragged_value) ++scene_revision_;
            collision_changed = collision_changed || is_collision_model(delta.resource);
            break;
        case DeltaKind::LightChanged:
            if (session_.commands().editor().light(delta.light) == nullptr) {
                selection_changed |= selection_.erase_light(delta.light);
            }
            break;
        // Slot words moved under every actor past the shift; the Inspector shows them.
        case DeltaKind::SlotsShifted:
            ++scene_revision_;
            selection_changed |= !selection_.empty();
            break;
        default:
            break;
        }
    }
    // counters_.hierarchy_rebuilds is the outline's "the tree changed" revision, so it counts updates too.
    if (session_.refresh_hierarchy(deltas) != HierarchyModel::Update::Unchanged) {
        ++counters_.hierarchy_rebuilds;
        ++content_revision_;   // a TransformChanged can be a new parent
        ++looks_revision_;
    }
    if (collision_changed) ++collision_revision_;
    if (materials_renamed) ++material_names_revision_;
    if (reset) selection_changed |= prune_selection();
    // Rows shift when lights are added or deleted; a selected scene light keeps its LightId, so its row is re-read.
    if (selection_.scene_object_ && selection_.scene_object_->type == SceneObjectRef::Type::Light) {
        const model::SceneLight* light =
            selection_.lights_.size() == 1 ? session_.commands().editor().light(selection_.lights_.front()) : nullptr;
        if (light == nullptr) {
            selection_.scene_object_.reset();
            selection_changed = true;
        } else {
            selection_.scene_object_->index = static_cast<u32>(light - document().lights.data());
            selection_.scene_object_->key = model::light_engine_id(*light);
        }
    }
    if (selection_.scene_object_ && selection_.scene_object_->type == SceneObjectRef::Type::VolumetricLight
        && selection_.scene_object_->index >= volumetric_lights().size()) {
        selection_.scene_object_.reset();
        selection_changed = true;
    }
    ++counters_.delta_batches;
    counters_.deltas += deltas.size();
    if (deltas.front().kind == DeltaKind::Reset) ++counters_.resets;
    // The verdict judged a document that no longer exists; the layout rules stand in until the next one.
    // Which parts bake is a setting, not a verdict, so it stays.
    bake_delta_ = {.lighting_bakes = bake_delta_.lighting_bakes, .probes_bakes = bake_delta_.probes_bakes};
    validator_.apply(document(), deltas, validation_context(), model::synced_live_index(document()));
    for (const DeltaListener& listener : delta_listeners_) listener(deltas);
    if (selection_changed) notify_selection();
}

// The rows of `family` that ask for an object, and whether the level holds it.
static std::vector<std::pair<std::string, bool>> family_object_rows(const model::Validator& validator, model::StoredMode family) {
    std::vector<std::pair<std::string, bool>> rows;
    for (const model::ModeRowResult& row : validator.mode_evidence().rows) {
        const bool object_row = row.kind != "level-fact" && (row.objective.empty() || row.objective_present);
        if (row.mode == family && object_row) rows.emplace_back(row.id, row.have >= row.min);
    }
    return rows;
}

// A project may have lost required objects before it was saved, so what it should hold is read from the game's level.
void EditorController::note_family_rows() {
    const model::StoredMode family = validation_context().family_mode;
    if (family == model::StoredMode::Unset) return;
    const auto rows = family_object_rows(validator_, family);
    const auto note = [this](const auto& found) {
        for (const auto& [id, held] : found) {
            if (held && std::ranges::find(family_rows_held_, id) == family_rows_held_.end()) family_rows_held_.push_back(id);
        }
    };
    if (opened_with_spawns_) note(rows);
    const bool edited = !session_.untouched() || !session_.project_path().empty();
    const bool lacks_some = !opened_with_spawns_ || std::ranges::any_of(rows, [](const auto& row) { return !row.second; });
    if (edited && lacks_some && document().level.mode == model::StoredMode::Unset) {
        const model::Document* stock = donor_level(session_.settings().level_name);
        if (stock != nullptr && !model::gameplay::read_gameplay(*stock).spawns.empty()) {
            opened_with_spawns_ = true;
            model::Validator of_stock;
            of_stock.reset(*stock, validation_context());
            note(family_object_rows(of_stock, family));
        }
    }
    if (!family_rows_held_.empty()) validator_.refresh(document(), validation_context());
}

void EditorController::publish_reset() {
    if (session_.is_open()) {
        session_.commands().take_deltas();
        session_.commands().take_looks_changed();
    }
    validator_ = {};
    not_yet_editable_.clear();
    carried_rows_.clear();
    sound_owners_.reset();
    model_skeletons_.clear();
    carried_unread_.clear();
    import_poses_.reset();
    opened_with_spawns_ = false;
    family_rows_held_.clear();
    bake_delta_ = {};
    shape_key_check_.reset();
    co_loaded_keys_.clear();
    if (session_.is_open()) {
        not_yet_editable_ = importers::not_yet_editable(session_.carried());
        import_poses_ = codecs::import_pose_map(document());
        opened_with_spawns_ = !model::gameplay::read_gameplay(document()).spawns.empty();
        persist::CarriedSourceRead carried = persist::read_carried_source_rows(session_.carried(), session_.corpus());
        carried_rows_ = std::move(carried.rows);
        sound_owners_ = persist::sound_owners(session_.carried(), session_.corpus());
        model_skeletons_ = importers::listed_model_skeletons(session_.carried(), session_.corpus());
        for (const Diagnostic& d : carried.unread) std::fprintf(stderr, "mode checklist: %s: %s\n", d.code.c_str(), d.message.c_str());
        for (const std::string& type : carried.unread_types) carried_unread_.push_back(codecs::friendly_cr_name(type));
        validator_.reset(document(), validation_context());
        note_family_rows();
    }
    const SceneDelta reset{DeltaKind::Reset, {}, {}};
    ++collision_revision_;
    ++content_revision_;
    ++looks_revision_;
    ++counters_.publishes;
    ++counters_.delta_batches;
    ++counters_.deltas;
    ++counters_.resets;
    for (const DeltaListener& listener : delta_listeners_) listener({&reset, 1});
}

bool EditorController::prune_selection() {
    std::vector<ActorId> dead;
    for (ActorId id : selection_.actors()) {
        if (live_index(session_.hierarchy(), document().actors, id) == HierarchyModel::kInvalid) {
            dead.push_back(id);
        }
    }
    for (ActorId id : dead) selection_.erase(id);
    return !dead.empty();
}

void EditorController::notify_selection() {
    for (const SelectionListener& listener : selection_listeners_) listener(selection_);
}

// data/modes and the kit recipes, read once; null (reported once) when they do not load.
const persist::ModeChecklist* mode_checklist() {
    static const Result<persist::ModeChecklist> loaded = [] {
        Result<persist::ModeChecklist> r = persist::load_mode_checklist(EditorController::kits_directory());
        if (!r.has_value()) {
            for (const Diagnostic& d : r.diagnostics()) std::fprintf(stderr, "mode checklist: %s: %s\n", d.code.c_str(), d.message.c_str());
        }
        return r;
    }();
    return loaded.has_value() ? &loaded.value() : nullptr;
}

model::ValidationContext EditorController::validation_context() const {
    model::ValidationContext ctx;
    ctx.level_name = session_.settings().level_name;
    if (session_.settings().parent_level_name) ctx.parent_level_name = *session_.settings().parent_level_name;
    ctx.carried = &session_.carried();
    ctx.not_yet_editable = not_yet_editable_;
    ctx.carried_unread = carried_unread_;
    ctx.sound_owners = sound_owners();
    // A new map's lighting is not finished yet, which is no problem to list: the Finish lighting button says it.
    if (!session_.untouched()) ctx.carried_rule = importers::carried_rule;
    ctx.import_poses = import_poses_ ? &*import_poses_ : nullptr;
    ctx.bake = bake_delta_;
    ctx.opened_with_spawns = opened_with_spawns_;
    ctx.family_rows_held = family_rows_held_;
    ctx.waived_rows = model::mode::waived_rows(mode());
    // A stock goal or disc is found however its level wires it (mpl_lobby_b_arena's discs carry no looked-up name).
    ctx.found_by_name = [this](u64 nodeid) {
        return std::ranges::find(persist::stock_gameplay_hosts(), nodeid) != persist::stock_gameplay_hosts().end()
            || persist::named_gameplay_hosts(session_.document()).contains(nodeid);
    };
    ctx.imported_mesh = [this](u64 asset) {
        return std::ranges::any_of(session_.document().resources, [asset](const model::Resource& r) {
            return r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == asset;
        });
    };
    if (const std::optional<model::gameplay::Mode> family =
            stock_family_mode(session_.settings().level_name, session_.settings().parent_level_name.value_or(""))) {
        ctx.family_mode = *family == model::gameplay::Mode::Arena    ? model::StoredMode::Arena
                        : *family == model::gameplay::Mode::Combat ? model::StoredMode::Combat
                                                                     : model::StoredMode::Social;
    }
    if (session_.is_open()) {
        const ShapeKeyCheck& shapes = shape_key_check();
        ctx.shape_key_clashes = shapes.clashes;
        ctx.shape_keys_unread = shapes.unread;
        if (shapes.keys_known) {
            ctx.shape_held = [&shapes](u64 key) {
                return shapes.own.contains(key) || std::ranges::any_of(shapes.co_loaded->level_of, [key](const auto& arr) { return arr.contains(key); });
            };
        }
    }
    if (const persist::ModeChecklist* checklist = mode_checklist()) {
        ctx.mode_census = [this, checklist] { return persist::mode_census(*checklist, carried_rows_, checklist->kit_sources); };
    }
    // An unrecovered stock name is a hash (a prefab-only one carries it too): such an object reads as the Hierarchy
    // and the agent name it, its kind and its parent. The id index is built once per run, on the first such actor.
    auto by_id = std::make_shared<std::unordered_map<u32, const model::Actor*>>();
    ctx.label = [this, by_id](const model::Actor& actor) {
        const auto renamed = labels_.find(static_cast<u64>(actor.nodeid));
        if (renamed != labels_.end()) return renamed->second;
        ActorLabel own = actor_label_of(actor, session_.names());
        if (own.source != LabelSource::Hash && own.source != LabelSource::Prefab) return std::move(own.text);
        const model::Document& doc = session_.document();
        if (object_refs().describes(doc)) return object_ref_label(doc, actor, session_.names(), &labels_);
        if (by_id->empty()) {
            by_id->reserve(doc.actors.size());
            for (const model::Actor& a : doc.actors) by_id->emplace(static_cast<u32>(a.id), &a);
        }
        const model::Actor* parent = nullptr;
        if (actor.parent) {
            if (const auto it = by_id->find(static_cast<u32>(*actor.parent)); it != by_id->end()) parent = it->second;
        }
        return object_ref_label(actor, parent, session_.names(), &labels_);
    };
    return ctx;
}

const importers::CoLoadedShapeKeys& EditorController::co_loaded_keys(const std::string& level, const std::string& parent) const {
    const std::string key = level + "|" + parent;
    if (const auto it = co_loaded_keys_.find(key); it != co_loaded_keys_.end()) return it->second;

    static const std::unordered_map<std::string, std::string> roster_parents = [] {
        std::unordered_map<std::string, std::string> out;
        Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(dist::registry_dir() / "level_roster.tsv");
        if (roster.ok()) {
            for (persist::RosterEntry& entry : roster.value()) out.emplace(std::move(entry.name), std::move(entry.parent_name));
        }
        return out;
    }();
    const importers::ParentOf parent_of = [](std::string_view name) -> std::optional<std::string> {
        const auto it = roster_parents.find(std::string(name));
        return it == roster_parents.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    const std::vector<std::string> levels =
        importers::co_loaded_levels(level, parent, parent_of, dist::stock_level_loader, dist::stock_level_companions);
    return co_loaded_keys_.emplace(key, importers::co_loaded_shape_keys(session_.corpus(), levels)).first->second;
}

std::unordered_set<u64> EditorController::co_loaded_shape_keys(std::string_view parent) const {
    std::unordered_set<u64> keys;
    if (!session_.is_open()) return keys;
    for (const auto& array : co_loaded_keys(session_.settings().level_name, std::string(parent)).level_of)
        for (const auto& [key, level] : array) keys.insert(key);
    return keys;
}

const EditorController::ShapeKeyCheck& EditorController::shape_key_check() const {
    const std::string& level = session_.settings().level_name;
    const std::string  parent = session_.settings().parent_level_name.value_or("");
    ShapeKeyCheck& check = shape_key_check_.emplace(ShapeKeyCheck{level, parent, {}, {}});
    // The set the export writes (assembler/game_level_stage.cpp): stored shapes plus the ones placed kit members carry.
    Result<codecs::ShapeSet> set = codecs::compose_shape_set(document());
    if (!set.ok()) return check;
    const importers::CoLoadedShapeKeys& keys = co_loaded_keys(level, parent);
    if (!set.value().shapes.empty()) {
        check.clashes = importers::shape_key_clashes(set.value(), keys);
        check.unread = keys.unread;
    }
    for (const codecs::ShapeRef& shape : set.value().shapes) check.own.insert(shape.key);
    check.co_loaded = &keys;
    check.keys_known = keys.unread.empty();
    return check;
}

void EditorController::set_parent_level(std::string_view name) {
    session_.set_parent_level(name);
    publish_changes();
}

void EditorController::set_level_mode(std::string_view mode_key) {
    session_.set_rules_preset(std::string(mode_key));
    publish_changes();
}

void EditorController::set_bake_delta(model::BakeDelta delta) {
    if (delta == bake_delta_) return;
    bake_delta_ = std::move(delta);
    if (session_.is_open()) validator_.refresh(document(), validation_context());
}

const std::vector<std::string>& combat_submode_keys() {
    static const std::vector<std::string> keys = [] {
        std::ifstream      in(EditorController::kits_directory().parent_path() / "modes" / "combat_submodes.tsv", std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        Result<std::vector<std::string>> parsed = model::mode::parse_submode_keys(text.str());
        return parsed.has_value() ? parsed.value() : std::vector<std::string>{};
    }();
    return keys;
}

Status EditorController::refuse_on_validation_errors(std::string_view what) {
    if (validator_.errors() == 0) return {};
    Status status;
    for (const model::ValidationIssue& issue : validator_.issues()) {
        if (issue.severity != Severity::Blocking) continue;
        status.add({Severity::Blocking, issue.code, issue.message + " " + issue.fix, {}, {}});
    }
    const std::size_t errors = validator_.errors();
    const std::string summary = std::string(what) + " stopped: fix the "
        + (errors == 1 ? std::string("error") : std::to_string(errors) + " errors")
        + " in Check map first.";
    note_action({Severity::Blocking, "VAL.EXPORT.BLOCKED", summary, {}});
    status.add({Severity::Blocking, "VAL.EXPORT.BLOCKED", summary, {}, {}});
    return status;
}

model::mode::ModeSpec EditorController::mode() const {
    model::mode::ModeSpec spec = session_.mode_spec();
    spec.rules = session_.rule_edits();
    // The family is the level's preset; with none set it is the family the level plays as (its stock source's, else the
    // inferred one), never the spec's "social" default: a stock arena opened as-is is an arena.
    spec.family = std::string(play_preset().key);
    return spec;
}

const model::gameplay::Preset& EditorController::play_preset() const {
    namespace gp = model::gameplay;
    if (const std::optional<gp::Mode> chosen = gp::mode_from_key(session_.rules_preset())) return gp::preset_of(*chosen);
    // AF-1's must-fail: the spec's "social" default instead of the family the level plays as.
    if (gamemode::detail::checks_mutant() == gamemode::detail::ChecksMutant::GateFamilyFromSpec) return gp::preset_of(gp::Mode::Social);
    // A copy of a stock level plays its source's family, even after its goals or rules objects are deleted.
    const auto& project = session_.settings();
    if (const std::optional<gp::Mode> family = stock_family_mode(project.level_name, project.parent_level_name.value_or(""))) {
        return gp::preset_of(*family);
    }
    // The validator's mode: the stored one, else model::inferred_mode (the one guess kit insertion also makes).
    switch (validator_.mode()) {
        case model::LevelMode::Arena: return gp::preset_of(gp::Mode::Arena);
        case model::LevelMode::Combat: return gp::preset_of(gp::Mode::Combat);
        default: return gp::preset_of(gp::Mode::Social);
    }
}

Status EditorController::set_mode(model::mode::ModeSpec next, std::optional<model::rules::Edits> rules, std::string_view label, bool keep_open) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (edit_locked()) return refuse_locked();
    model::rules::Edits rules_after = rules ? std::move(*rules) : session_.rule_edits();
    if (next == session_.mode_spec() && rules_after == session_.rule_edits()) return {};
    const std::size_t depth = session_.commands().undo_depth();
    RuleEdit* step = nullptr;
    if (keep_open && !rule_undo_.empty()) {
        RuleEdit& last = rule_undo_.back();
        if (last.mode && last.mode->open && last.mode->label == label && last.doc_depth == depth && last.serial == side_serial_) step = &last;
    }
    if (step == nullptr) {
        RuleEdit made;
        made.mode = RuleEdit::ModeSwap{session_.mode_spec(), {}, session_.rule_edits(), {}, std::string(label), keep_open};
        made.doc_depth = depth;
        made.serial = ++side_serial_;
        step = &rule_undo_.emplace_back(std::move(made));
    }
    step->mode->after = next;
    step->mode->rules_after = rules_after;
    rule_redo_.clear();
    label_redo_.clear();
    put_mode(next, rules_after);
    return {};
}

void EditorController::seal_mode_step() {
    if (!rule_undo_.empty() && rule_undo_.back().mode) rule_undo_.back().mode->open = false;
}

Status EditorController::submit_with_mode(persist::AuthoredCommand command, model::mode::ModeSpec next, std::string label,
                                          std::optional<model::rules::Edits> rules, CommandId join) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (edit_locked()) return refuse_locked();
    const model::mode::ModeSpec before = session_.mode_spec();
    if (Status s = apply_grouped(std::move(command), join, label, label); !s.ok()) return s;
    const model::rules::Edits rules_after = rules ? std::move(*rules) : session_.rule_edits();
    RuleEdit made;
    made.mode = RuleEdit::ModeSwap{before, next, session_.rule_edits(), rules_after, label, false};
    made.doc_depth = session_.commands().undo_depth();
    made.serial = ++side_serial_;
    made.joins_doc_step = true;
    rule_undo_.push_back(std::move(made));
    rule_redo_.clear();
    label_redo_.clear();
    put_mode(next, rules_after);
    return {};
}

void EditorController::put_mode(const model::mode::ModeSpec& spec, const model::rules::Edits& rules) {
    session_.set_mode_spec(spec);
    session_.set_rule_edits(rules);
    ++counters_.side_edits;
    session_.seal_history();
}

std::string EditorController::side_label(SideEdit side, bool redo) const {
    if (side == SideEdit::Label) return (redo ? label_redo_ : label_undo_).back().label;
    const RuleEdit& edit = redo ? rule_redo_.back() : rule_undo_.back();
    return edit.mode ? edit.mode->label : "Edit rules";
}

std::vector<Diagnostic> EditorController::mode_checks() const {
    const script::GraphStore* store = session_.graphs().get();
    ModeChecksKey key{counters_.publishes, counters_.side_edits, store, store ? store->revision() : 0, session_.project_events().all().size(),
                      gamemode::request_family(*this), session_.export_map_name(), gamemode::detail::events_unchecked_for_test()};
    if (mode_checks_cache_ && mode_checks_cache_->key == key &&
        gamemode::detail::checks_mutant() != gamemode::detail::ChecksMutant::ModeChecksUncached) {
        return mode_checks_cache_->checks;
    }
    ++mode_check_builds_;
    model::mode::ModeSpec spec = mode();
    // The mutant reads the stored family ("social" with no preset), as the checks did before mode() took the played one.
    if (gamemode::detail::checks_mutant() == gamemode::detail::ChecksMutant::GateFamilyFromSpec) spec.family = session_.mode_spec().family;
    const bool has_graph = spec.rules_graph != 0 && !script::script_instances_of(session_.document(), spec.rules_graph).empty();
    std::vector<Diagnostic> out = model::mode::mode_issues(spec, {has_graph, validator_.mode_evidence().rows, combat_submode_keys(), gamemode::ingame_checked()});

    // F9 G4: the parts, the mode graph's state and the server gate of every attached graph.
    gamemode::PartFacts facts;
    facts.library = gamemode::mode_starter_library();
    facts.graphs = store;
    facts.event_roles_tsv = gamemode::event_roles_text();
    // mode() takes its family from the request family, so the AF-1 regression the mutant plants is the stored spec's
    // family ("social" on a level with no mode).
    facts.request_family = gamemode::detail::checks_mutant() == gamemode::detail::ChecksMutant::GateFamilyFromSpec ? session_.mode_spec().family
                                                                                                                 : key.request_family;
    facts.mode_load_error = session_.mode_load_error();
    facts.doc = &session_.document();
    const auto gameplay = model::gameplay::read_gameplay(session_.document());
    std::array<u32, 2>& have = facts.spawns_per_team.emplace();
    for (const model::gameplay::Spawn& spawn : gameplay.spawns) {
        if (spawn.team == model::gameplay::Team::Blue) ++have[0];
        else if (spawn.team == model::gameplay::Team::Orange) ++have[1];
    }
    const script::EventRegistry events = gamemode::mode_events(session_.document(), store, session_.export_map_name(), &session_.project_events());
    if (!gamemode::detail::events_unchecked_for_test()) facts.events = &events;
    facts.project_events = &session_.project_events();
    if (facts.library != nullptr) facts.graph_state = gamemode::graph_state(spec, store, *facts.library, *this);
    std::vector<gamemode::HostGraph> host_graphs;
    std::vector<std::shared_ptr<const script::AuthoredGraph>> held;
    if (store != nullptr) {
        for (const script::Attached& a : script::attached_scripts(session_.document(), *store, session_.export_map_name())) {
            if (!a.graph || std::ranges::find(host_graphs, *a.graph, &gamemode::HostGraph::name) != host_graphs.end()) continue;
            if (std::shared_ptr<const script::AuthoredGraph> g = store->get(*a.graph)) {
                host_graphs.push_back({*a.graph, g.get(), spec.rules_graph != 0 && a.asset == spec.rules_graph, a.asset});
                held.push_back(std::move(g));
            }
        }
    }
    facts.host_graphs = host_graphs;
    facts.identities = gamemode::identity_table().rows;
    facts.published_values = gamemode::published_values_table();
    std::vector<Diagnostic> parts = gamemode::part_issues(spec, facts);
    // One finding per problem: an unbuilt or missing mode graph replaces the template's stale stamp and the
    // missing rules graph.
    if (std::ranges::any_of(parts, [](const Diagnostic& d) { return d.code == "MODE.GRAPH.STALE" || d.code == "MODE.GRAPH.MISSING"; })) {
        std::erase_if(out, [](const Diagnostic& d) { return d.code == "MODE.TEMPLATE.STALE" || d.code == "MODE.NO_RULES_GRAPH"; });
    }
    out.insert(out.end(), std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
    mode_checks_cache_ = ModeChecksCache{std::move(key), out};
    return out;
}

}  // namespace echo::ui
