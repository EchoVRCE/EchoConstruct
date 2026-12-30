#include "agent/row_source.hpp"
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <unordered_set>

#include <echo/document-model/doc_index.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/controller.hpp>
#include <ui/material_api.hpp>
#include <ui/session.hpp>
#include <ui/views.hpp>

#include "agent/spatial_math.hpp"

namespace echo::agent {

namespace {

bool contains_word(std::string_view text, std::string_view word) {
    const auto it = std::search(text.begin(), text.end(), word.begin(), word.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
    return it != text.end();
}

constexpr f32 kEmptyActorHalf = 0.125f;   // an actor with nothing drawn: a 0.25 m cube at its pivot

// Stock actors store no name; the Outliner shows the name their nodeid resolves to, and roles read the same text.
std::string role_text(const model::Actor& actor, const ui::NameTable* names) {
    if (names == nullptr) return actor.name;
    ui::ActorLabel label = ui::actor_label_of(actor, *names);
    return label.source == ui::LabelSource::Hash ? std::string() : std::move(label.text);
}

ActorRow make_row(HandleTable& handles_, const model::Actor& actor, std::string_view label, bool has_children,
                  std::optional<Aabb> bounds, std::span<const ui::EditorController::PropMaterialSlot> slots) {
    ActorRow r{};
    r.nodeid = static_cast<u64>(actor.nodeid);
    r.handle = handles_.handle(handle_key(actor));
    r.id = actor.id;
    r.name = actor.name;
    r.kind = static_cast<u8>(ui::actor_kind_of(actor, has_children));
    r.f2_kind = CsNameHash{};
    r.region = kNoRegion;
    const Vec3 pivot = actor.transform.pos;
    r.bounds = bounds.value_or(box_around(pivot, {kEmptyActorHalf, kEmptyActorHalf, kEmptyActorHalf}));
    r.yaw = yaw_deg_of(actor.transform.rot);
    r.up_axis = up_axis_of(actor.transform.rot, &r.tilted);
    if (actor.parent) r.parent = static_cast<u32>(*actor.parent);
    // Roles come from component type names and the actor's label; team from the label (blue / orange).
    u32 tags = ui::actor_model_asset(actor) != 0 ? kTagHasMesh : kTagMarker;
    u16 scripts = 0;
    for (const model::ComponentInstance& c : actor.components) {
        const std::string type = ui::component_display_name(c);
        if (contains_word(type, "trigger")) tags |= kTagTrigger;
        if (contains_word(type, "teleport")) tags |= kTagTeleport;
        if (contains_word(type, "light")) tags |= kTagLight;
        if (contains_word(type, "script")) ++scripts;
    }
    if (contains_word(label, "spawn")) tags |= kTagSpawn;
    if (contains_word(label, "goal")) tags |= kTagGoal;
    if (contains_word(label, "backdrop") || contains_word(label, "skybox")) tags |= kTagBackdrop;
    if (scripts) tags |= kTagScript;
    r.tags = tags;
    r.scripts = scripts;
    r.team = contains_word(label, "blue") ? kTeamBlue : contains_word(label, "orange") ? kTeamOrange : kTeamNone;
    r.mats.clear();
    r.mats.reserve(slots.size());
    for (const auto& slot : slots) r.mats.push_back(slot.material);
    r.mat_count = static_cast<u8>(std::min<std::size_t>(slots.size(), 255));
    r.facing = facing_from_bounds(r.bounds);
    r.facing_estimated = true;
    r.created_by = kCreatedByUser;
    return r;
}

}  // namespace

DocumentRowSource::DocumentRowSource(const model::Document& doc, const render::LiveScene* live, HandleTable& handles, DocVer ver,
                                     const ui::EditorController* controller, const ui::NameTable* names)
    : doc_(doc), live_(live), handles_(handles), ver_(ver), controller_(controller),
      names_(names != nullptr ? names : controller != nullptr ? &controller->session().names() : nullptr) {}

static u64 level_hash_of(std::string_view level) {
    u64 h = 0xcbf29ce484222325ull;
    for (const char c : level) h = (h ^ static_cast<unsigned char>(c)) * 0x100000001b3ull;
    return h;
}

void HandleTable::set_level(const std::string& level) { level_hash_.store(level_hash_of(level), std::memory_order_relaxed); }

u64 HandleTable::salt() const noexcept { return g_mutant_handles_any_level ? 0 : level_hash_.load(std::memory_order_relaxed); }

// The handle grammar, spelled nowhere else (FWR-109): <kind char><separator><decimal number>.
constexpr char kActorChar = 'a';
constexpr char kLightChar = 'l';
constexpr char kSeparator = ':';
constexpr char kActorPrefix[] = {kActorChar, kSeparator};
constexpr char kLightPrefix[] = {kLightChar, kSeparator};

static std::string_view prefix_of(HandleKind kind) {
    return kind == HandleKind::Light ? std::string_view(kLightPrefix, 2) : std::string_view(kActorPrefix, 2);
}

static std::string spelled(HandleKind kind, u64 number) { return std::string(prefix_of(kind)) + std::to_string(number); }

// The number a handle of `kind` spells, unsalted; nullopt when it is not that kind's prefix and a whole number.
static std::optional<u64> number_of(std::string_view handle, HandleKind kind) noexcept {
    const std::string_view prefix = prefix_of(kind);
    if (!handle.starts_with(prefix) || handle.size() == prefix.size()) return std::nullopt;
    u64 n = 0;
    const char* end = handle.data() + handle.size();
    const auto [ptr, ec] = std::from_chars(handle.data() + prefix.size(), end, n);
    if (ec != std::errc{} || ptr != end) return std::nullopt;
    return n;
}

std::optional<HandleKind> handle_kind(std::string_view handle) {
    for (const HandleKind kind : {HandleKind::Actor, HandleKind::Light})
        if (handle.starts_with(prefix_of(kind))) return kind;
    return std::nullopt;
}

bool is_handle(std::string_view handle) noexcept {
    const std::optional<HandleKind> kind = handle_kind(handle);
    return kind && number_of(handle, *kind);
}

std::string spelled_handle(HandleKind kind, u64 number) { return spelled(kind, number); }

std::string HandleTable::handle(u64 key, HandleKind kind) {
    if (perf::mutant("ux2c3-session-handles")) {
        std::lock_guard lock(mutex_);
        SessionNumbers& session = session_[static_cast<u8>(kind)];
        auto [it, fresh] = session.numbers.try_emplace(key, static_cast<u32>(session.keys.size() + 1));
        if (fresh) session.keys.push_back(key);
        return spelled(kind, it->second);
    }
    return spelled(kind, key ^ salt());
}

std::optional<u64> HandleTable::key_of(std::string_view handle, HandleKind kind) const {
    const std::optional<u64> number = number_of(handle, kind);
    if (!number) return std::nullopt;
    const u64 n = *number;
    if (perf::mutant("ux2c3-session-handles")) {
        std::lock_guard lock(mutex_);
        const SessionNumbers& session = session_[static_cast<u8>(kind)];
        if (n == 0 || n > session.keys.size()) return std::nullopt;
        return session.keys[n - 1];
    }
    return n ^ salt();
}

HandleTable& editor_handles() {
    static HandleTable table;
    return table;
}

u64 handle_key(const model::Actor& a) {
    if (g_mutant_handles_by_actorid) return (u64{1} << 63) | static_cast<u32>(a.id);
    return static_cast<u64>(a.nodeid);
}

std::string handle_of(const model::Actor& a) { return editor_handles().handle(handle_key(a)); }

std::optional<std::string> handle_of_id(const model::Document& doc, ActorId id) {
    // FWR-96's must-fail arm: the ActorId taken as the key, as prefab.apply once spelled its handles.
    if (perf::mutant("ux2c3-prefab-actorid-handle")) return editor_handles().handle(static_cast<u64>(static_cast<u32>(id)));
    const model::Actor* actor = model::find_actor(doc, id);
    if (actor == nullptr) return std::nullopt;
    return handle_of(*actor);
}

std::string light_handle(LightId id) { return editor_handles().handle(static_cast<u32>(id), HandleKind::Light); }

std::string light_shown_name(const model::SceneLight& light) {
    // FWR-101's must-fail arm: the kind label every light of a kind shares, the GUI's name ignored.
    if (!light.name.empty() && !perf::mutant("ux2c3-light-kind-name")) return light.name;
    const LightKind kind = model::read_fields(light).kind;
    const char* word = kind == LightKind::Spot ? "spot" : kind == LightKind::Directional ? "directional" : "point";
    return std::string("unnamed ") + word + " light #" + std::to_string(static_cast<u32>(light.id));
}

std::optional<LightId> light_of_handle(std::string_view handle) {
    const std::optional<u64> key = editor_handles().key_of(handle, HandleKind::Light);
    // A key past 32 bits is a handle from another level: no light of this one has it.
    if (!key || *key > std::numeric_limits<u32>::max()) return std::nullopt;
    return static_cast<LightId>(static_cast<u32>(*key));
}

std::optional<ActorId> actor_of_handle(const model::Document& doc, std::string_view handle) {
    const std::optional<u64> key = editor_handles().key_of(handle);
    if (!key) return std::nullopt;
    for (const model::Actor& a : doc.actors)
        if (handle_key(a) == *key) return a.id;
    return std::nullopt;
}

std::vector<ActorId> actors_of_handles(const model::Document& doc, std::span<const std::string> handles) {
    std::unordered_map<u64, ActorId> by_key;
    by_key.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) by_key.emplace(handle_key(a), a.id);
    std::vector<ActorId> out;
    out.reserve(handles.size());
    for (const std::string& h : handles) {
        const std::optional<u64> key = editor_handles().key_of(h);
        if (!key) continue;
        if (const auto it = by_key.find(*key); it != by_key.end()) out.push_back(it->second);
    }
    return out;
}

std::vector<std::optional<ActorRow>> DocumentRowSource::read_rows(std::span<const model::Actor* const> actors, bool with_slots) const {
    rows_read_ += actors.size();
    std::vector<char> has_children(actors.size());
    const auto& index = model::index_of(doc_);
    for (std::size_t k = 0; k < actors.size(); ++k) has_children[k] = !index.children(actors[k]->id).empty();
    std::vector<std::optional<Aabb>> bounds(actors.size());
    if (live_) {
        for (std::size_t k = 0; k < actors.size(); ++k) {
            const u32 live_index = live_->actor_index(actors[k]->id);
            if (live_index == render::LiveScene::kNone) continue;
            for (const u32 p : live_->placements_of(live_index)) {
                if (p >= live_->document_placements()) break;   // ascending; layer placements follow the document's
                const Aabb b = live_->world_bounds(p);
                bounds[k] = bounds[k] ? merged(*bounds[k], b) : b;
            }
        }
    }
    using Slot = ui::EditorController::PropMaterialSlot;
    std::vector<std::vector<Slot>> slots;
    if (with_slots && controller_ != nullptr) {
        std::vector<ActorId> ids;
        ids.reserve(actors.size());
        for (const model::Actor* a : actors) ids.push_back(a->id);
        slots = controller_->prop_material_slots(ids);
    }
    std::vector<std::optional<ActorRow>> rows;
    rows.reserve(actors.size());
    for (std::size_t k = 0; k < actors.size(); ++k) {
        const std::span<const Slot> drawn = slots.empty() ? std::span<const Slot>{} : std::span<const Slot>(slots[k]);
        rows.push_back(make_row(handles_, *actors[k], role_text(*actors[k], names_), has_children[k] != 0, bounds[k], drawn));
    }
    return rows;
}

std::optional<ActorRow> DocumentRowSource::row_of(ActorId id) const {
    const model::Actor* actor = model::find_actor(doc_, id);
    if (!actor) return std::nullopt;
    return std::move(read_rows(std::span(&actor, 1), true).front());
}

std::optional<ActorRow> DocumentRowSource::moved_row_of(ActorId id) const {
    const model::Actor* actor = model::find_actor(doc_, id);
    if (!actor) return std::nullopt;
    return std::move(read_rows(std::span(&actor, 1), false).front());
}

std::vector<std::optional<ActorRow>> DocumentRowSource::rows_of(std::span<const ActorId> ids) const {
    std::unordered_map<u32, const model::Actor*> by_id;
    for (const model::Actor& a : doc_.actors) by_id.emplace(static_cast<u32>(a.id), &a);
    std::vector<const model::Actor*> present;
    std::vector<std::size_t>         at;
    for (std::size_t k = 0; k < ids.size(); ++k)
        if (const auto it = by_id.find(static_cast<u32>(ids[k])); it != by_id.end()) {
            present.push_back(it->second);
            at.push_back(k);
        }
    std::vector<std::optional<ActorRow>> read = read_rows(present, true);
    std::vector<std::optional<ActorRow>> out(ids.size());
    for (std::size_t j = 0; j < at.size(); ++j) out[at[j]] = std::move(read[j]);
    return out;
}

std::vector<ActorRow> DocumentRowSource::all_rows() const {
    std::vector<const model::Actor*> actors;
    actors.reserve(doc_.actors.size());
    for (const model::Actor& a : doc_.actors) actors.push_back(&a);
    std::vector<ActorRow> rows;
    rows.reserve(actors.size());
    for (std::optional<ActorRow>& r : read_rows(actors, true)) rows.push_back(std::move(*r));
    return rows;
}

std::optional<std::vector<ActorId>> DocumentRowSource::actors_drawing(ResourceId id) const {
    const auto res = std::find_if(doc_.resources.begin(), doc_.resources.end(), [id](const model::Resource& r) { return r.id == id; });
    if (res == doc_.resources.end()) return std::nullopt;   // gone: what drew it is unknown
    if (res->kind != model::ResourceKind::Mesh && res->kind != model::ResourceKind::ModelEdit) return std::vector<ActorId>{};
    if (!drawers_) {
        drawers_.emplace();
        for (const model::Actor& a : doc_.actors) {
            const u64                asset = ui::actor_model_asset(a);
            const std::optional<u64> placed = importers::static_model_of(a);
            if (asset != 0) (*drawers_)[asset].push_back(a.id);
            if (placed && *placed != asset) (*drawers_)[*placed].push_back(a.id);
        }
    }
    const auto it = drawers_->find(static_cast<u64>(res->name));
    if (it == drawers_->end()) return std::nullopt;   // no actor names it directly: re-read every row
    return it->second;
}

bool DocumentRowSource::names_material(ResourceId id) const {
    const auto res = std::find_if(doc_.resources.begin(), doc_.resources.end(), [id](const model::Resource& r) { return r.id == id; });
    return res == doc_.resources.end() || res->kind == model::ResourceKind::MaterialEdit;
}

std::vector<MaterialNote> DocumentRowSource::materials() const {
    std::vector<MaterialNote> out;
    if (controller_ == nullptr) return out;
    for (const ui::MaterialSummary& m : ui::project_materials(*controller_))
        out.push_back({m.key, m.base, m.label, static_cast<u8>(m.reach), m.note});
    std::sort(out.begin(), out.end(), [](const MaterialNote& a, const MaterialNote& b) { return a.key < b.key; });
    return out;
}

}  // namespace echo::agent
