// UI_GIZMOS U0 (§8.1): canvas rows, modes, placement classes, receivers, transforms and duplicates.
#include <ui/canvas_rows.hpp>
#include <ui/screen_start.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/persistence/minted_name.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <ui/gizmo_model.hpp>
#include <ui/object_names.hpp>

namespace echo::ui {
namespace {

constexpr FieldId kUiAsset{21}, kScaleMin{22}, kScaleMax{23}, kPixels{24}, kTransform{28}, kModel{29}, kTexture{30};
constexpr FieldId kInitRotation{21}, kInitPosition{22}, kInitScale{23}, kParentTransform{27};
constexpr FieldId kSharedModel{21}, kSharedTexture{22}, kSharedSourceActor{23}, kSharedSourceCanvas{26};

// Not every type has an emitter; the component-space table names every stock one.
CsNameHash system_named(std::string_view type) noexcept {
    if (const CsNameHash s = codecs::system_of_type(type); s != CsNameHash{}) return s;
    for (const codecs::ComponentSpaceKey& k : codecs::component_space_keys()) {
        if (k.type_name == type) return static_cast<CsNameHash>(k.system);
    }
    return CsNameHash{};
}

struct Systems {
    CsNameHash canvas = system_named("CCanvasUICRWin10");
    CsNameHash shared = system_named("CSharedCanvasUICRWin10");
    CsNameHash texture_override = system_named("CTextureOverrideCRWin10");
    CsNameHash billboard = system_named("CBillboardCRWin10");
    CsNameHash transform = system_named("CTransformCRWin10");
    CsNameHash button = system_named("CR15ButtonInteractCRWin10");
    CsNameHash models[3] = {system_named("CStaticInstanceModelCRWin10"), system_named("CInstanceModelCRWin10"), system_named("CModelCRWin10")};
    bool is_model(CsNameHash s) const noexcept { return s == models[0] || s == models[1] || s == models[2]; }
};

const Systems& systems() {
    static const Systems s;
    return s;
}

// The level's button records are keyed by the registry, not by the presentation layout's ordinals.
struct ButtonFields {
    bool ok = false;
    model::FieldRef attach_model, trigger_min[3], trigger_max[3], push_dir[3];
};

const ButtonFields& button_fields() {
    static const ButtonFields resolved = [] {
        ButtonFields out;
        const CsNameHash system = systems().button;
        const auto take = [system](std::string_view name, model::FieldRef& slot) {
            Result<model::FieldRef> ref = model::FieldAccess::resolve(system, name);
            if (!ref.ok()) return false;
            slot = ref.value();
            return true;
        };
        const char* axes[3] = {".x", ".y", ".z"};
        out.ok = take("attachmodelname", out.attach_model);
        for (int k = 0; k < 3 && out.ok; ++k) {
            out.ok = take(std::string("triggerminbounds") + axes[k], out.trigger_min[k])
                     && take(std::string("triggermaxbounds") + axes[k], out.trigger_max[k])
                     && take(std::string("modelattachpushdir") + axes[k], out.push_dir[k]);
        }
        return out;
    }();
    return resolved;
}

const model::FieldValue* field_of(const model::ComponentInstance& c, FieldId id) noexcept {
    for (const auto& [field, value] : c.fields) {
        if (field == id) return &value;
    }
    return nullptr;
}

// A symbol field's value; 0 when absent or unset (0 or all ones).
u64 symbol_of(const model::ComponentInstance& c, FieldId id) noexcept {
    const model::FieldValue* v = field_of(c, id);
    if (v == nullptr) return 0;
    u64 value = 0;
    if (const Symbol64* s = std::get_if<Symbol64>(&v->v)) value = static_cast<u64>(*s);
    else if (const u64* u = std::get_if<u64>(&v->v)) value = *u;
    return value == codecs::kUnsetSymbol ? 0 : value;
}

f32 f32_of(const model::ComponentInstance& c, FieldId id) noexcept {
    const model::FieldValue* v = field_of(c, id);
    const f32* f = v != nullptr ? std::get_if<f32>(&v->v) : nullptr;
    return f != nullptr ? *f : 0.f;
}

f32 f32_of(const model::ComponentInstance& c, model::FieldRef ref) noexcept {
    const model::FieldValue* v = model::FieldAccess::read(c, ref);
    const f32* f = v != nullptr ? std::get_if<f32>(&v->v) : nullptr;
    return f != nullptr ? *f : 0.f;
}

u64 symbol_of(const model::ComponentInstance& c, model::FieldRef ref) noexcept {
    const model::FieldValue* v = model::FieldAccess::read(c, ref);
    if (v == nullptr) return 0;
    u64 value = 0;
    if (const Symbol64* s = std::get_if<Symbol64>(&v->v)) value = static_cast<u64>(*s);
    else if (const u64* u = std::get_if<u64>(&v->v)) value = *u;
    return value == codecs::kUnsetSymbol ? 0 : value;
}

// The game shows a button's screen on the model its CR15ButtonInteract attaches to: a joint of the actor's own
// `attachmodelname` model (CR15ButtonInteractCS init skips the attach when the actor has none).
// When that model holds no surface with the replaced texture, the preview shows the screen on the trigger
// volume's face that looks against the push direction, where the button is pressed.
std::optional<ButtonFace> button_face(const model::Actor& actor) {
    const ButtonFields& fields = button_fields();
    if (!fields.ok) return std::nullopt;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != systems().button || symbol_of(c, fields.attach_model) == 0) continue;
        f32 lo[3], hi[3], push[3];
        for (int k = 0; k < 3; ++k) {
            lo[k] = f32_of(c, fields.trigger_min[k]);
            hi[k] = f32_of(c, fields.trigger_max[k]);
            push[k] = f32_of(c, fields.push_dir[k]);
        }
        int axis = 0;
        for (int k = 1; k < 3; ++k)
            if (std::abs(push[k]) > std::abs(push[axis])) axis = k;
        const int up = axis == 1 ? 2 : 1;
        const int across = 3 - axis - up;
        if (push[axis] == 0.f || !(hi[up] > lo[up]) || !(hi[across] > lo[across])) return std::nullopt;
        f32 out[3]{}, y[3]{}, centre[3]{};
        out[axis] = push[axis] > 0.f ? -1.f : 1.f;
        y[up] = 1.f;
        const f32 x[3]{y[1] * out[2] - y[2] * out[1], y[2] * out[0] - y[0] * out[2], y[0] * out[1] - y[1] * out[0]};
        centre[axis] = push[axis] > 0.f ? lo[axis] : hi[axis];
        centre[up] = 0.5f * (lo[up] + hi[up]);
        centre[across] = 0.5f * (lo[across] + hi[across]);
        ButtonFace face{hi[across] - lo[across], hi[up] - lo[up], {}};
        for (int r = 0; r < 3; ++r) {
            face.local.m[r * 4 + 0] = x[r];
            face.local.m[r * 4 + 1] = y[r];
            face.local.m[r * 4 + 2] = out[r];
            face.local.m[r * 4 + 3] = centre[r];
        }
        return face;
    }
    return std::nullopt;
}

Trs local_pose(const model::ComponentInstance& transform) noexcept {
    Trs t;
    if (const model::FieldValue* v = field_of(transform, kInitRotation); v != nullptr) {
        if (const Quat* q = std::get_if<Quat>(&v->v)) t.rot = *q;
    }
    if (const model::FieldValue* v = field_of(transform, kInitPosition); v != nullptr) {
        if (const Vec3* p = std::get_if<Vec3>(&v->v)) t.pos = *p;
    }
    if (const model::FieldValue* v = field_of(transform, kInitScale); v != nullptr) {
        if (const Vec3* s = std::get_if<Vec3>(&v->v)) t.scale = *s;
    }
    return t;
}

bool bits_equal(f32 a, f32 b) noexcept { return std::memcmp(&a, &b, sizeof a) == 0; }

// The actor's own CTransform row: the one named after the actor, else its first.
const model::ComponentInstance* own_transform(const model::Actor& actor) noexcept {
    const model::ComponentInstance* first = nullptr;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != systems().transform) continue;
        if (static_cast<u64>(c.instance_name) == static_cast<u64>(actor.nodeid)) return &c;
        if (first == nullptr) first = &c;
    }
    return first;
}

// §8.1 rule 2: bit-exact identity, no tolerance (an actor at 1e-7 is World).
bool identity_pose(const model::Actor& actor) noexcept {
    const model::ComponentInstance* transform = own_transform(actor);
    const Trs t = transform != nullptr ? local_pose(*transform) : actor.transform;
    return bits_equal(t.pos.x, 0.f) && bits_equal(t.pos.y, 0.f) && bits_equal(t.pos.z, 0.f) && bits_equal(t.rot.x, 0.f) &&
           bits_equal(t.rot.y, 0.f) && bits_equal(t.rot.z, 0.f) && bits_equal(t.rot.w, 1.f);
}

std::string actor_label(const model::Actor& actor) {
    return shown_object_name(actor);
}

class Builder {
public:
    Builder(const model::Document& doc, const CanvasRowsInputs* inputs)
        : doc_(doc), exists_(inputs != nullptr ? &inputs->exists : nullptr) {
        if (inputs != nullptr) carried_docking_.insert(inputs->view_docking_actors.begin(), inputs->view_docking_actors.end());
        index_.reserve(doc.actors.size());
        for (std::size_t i = 0; i < doc.actors.size(); ++i) index_.emplace(static_cast<u32>(doc.actors[i].id), static_cast<u32>(i));
        docked_.assign(doc.actors.size(), kUnknown);
    }

    CanvasRowSet run() {
        for (const model::Actor& actor : doc_.actors) add_actor(actor);
        resolve_shared();
        collect_distinct();
        return std::move(out_);
    }

private:
    static constexpr u8 kUnknown = 2;

    void add_actor(const model::Actor& actor) {
        u32  receiver_rows = 0;
        bool billboard = false;
        for (const model::ComponentInstance& c : actor.components) {
            receiver_rows += c.system == systems().texture_override;
            billboard = billboard || c.system == systems().billboard;
        }
        const std::size_t first_row = out_.rows.size();
        // CanvasRow::row counts canonical order, as persist::actor_canvas_copy does.
        std::vector<const model::ComponentInstance*> canvases;
        for (const model::ComponentInstance* c : model::components_in_canonical_order(actor))
            if (c->system == systems().canvas) canvases.push_back(c);
        bool any_override = false;
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system == systems().shared) {
                shared_.push_back(&c);
                out_.shared.push_back({actor.id, std::nullopt, symbol_of(c, kSharedSourceCanvas), std::nullopt, symbol_of(c, kSharedTexture)});
                check_shared_model(actor, c);
                continue;
            }
            if (c.system != systems().canvas) continue;
            CanvasRow row{};
            row.actor = actor.id;
            row.row = static_cast<u32>(std::ranges::find(canvases, &c) - canvases.begin());
            row.canvas = symbol_of(c, kUiAsset);
            row.component = static_cast<u64>(c.instance_name);
            row.pixels = f32_of(c, kPixels);
            row.scale_min = f32_of(c, kScaleMin);
            row.scale_max = f32_of(c, kScaleMax);
            row.billboard = billboard;
            row.texture = symbol_of(c, kTexture);
            const u64 model = symbol_of(c, kModel);
            if (model != 0 || row.texture != 0) {
                any_override = true;
                override_row(actor, model, receiver_rows, row);
            } else {
                free_row(actor, symbol_of(c, kTransform), row);
            }
            if (row.canvas == 0 || (exists_ != nullptr && *exists_ && !(*exists_)(row.canvas))) {
                issue(Severity::Warning, "CANVAS.MISSING",
                      "Canvas " + foundation::id_name(row.canvas, foundation::IdKind::Asset) + " on actor " + actor_label(actor) + " is not in the game data", actor);
            }
            for (std::size_t i = first_row; i < out_.rows.size(); ++i) {
                const CanvasRow& earlier = out_.rows[i];
                if (earlier.duplicate_of == CanvasRow::kNone && earlier.canvas == row.canvas && earlier.mode == row.mode &&
                    std::memcmp(earlier.world.m, row.world.m, sizeof row.world.m) == 0) {
                    row.duplicate_of = static_cast<u32>(i);
                    break;
                }
            }
            row_names_.push_back(static_cast<u64>(c.instance_name));
            out_.rows.push_back(std::move(row));
        }
        if (receiver_rows > 0 && !any_override) ++out_.receivers_without_canvas;
        if (out_.rows.size() > first_row) actor_rows_.emplace(static_cast<u32>(actor.id), std::pair<u32, u32>(static_cast<u32>(first_row), static_cast<u32>(out_.rows.size())));
    }

    void override_row(const model::Actor& actor, u64 model, u32 receiver_rows, CanvasRow& row) {
        row.mode = CanvasMode::Override;
        row.placement = CanvasPlacement::World;
        row.world = render::affine_from_trs(actor.transform);
        for (std::size_t i = 0; i < actor.components.size(); ++i) {
            const model::ComponentInstance& c = actor.components[i];
            if (systems().is_model(c.system) && (model == 0 || static_cast<u64>(c.instance_name) == model)) {
                row.placements.push_back(static_cast<u32>(i));
            }
        }
        row.button_face = button_face(actor);
        if (row.placements.empty()) {
            issue(Severity::Warning, "CANVAS.NO_TARGET",
                  "Canvas on actor " + actor_label(actor) + " targets model " + foundation::id_name(model, foundation::IdKind::Model) + ", which the actor does not carry", actor);
        }
        if (receiver_rows == 0) {
            issue(Severity::Warning, "CANVAS.NO_RECEIVER", "No TextureOverride component on actor " + actor_label(actor), actor);
            return;
        }
        row.receiver = actor.id;
        // Audit W5: the canvas registers with the actor's first TextureOverride row (canonical order).
        if (receiver_rows > 1) {
            issue(Severity::Info, "CANVAS.RECEIVER_ROWS",
                  "Actor " + actor_label(actor) + " has " + std::to_string(receiver_rows) +
                      " TextureOverride components; its canvases register with the first", actor);
        }
    }

    void free_row(const model::Actor& actor, u64 transform, CanvasRow& row) {
        row.mode = CanvasMode::Free;
        const u32 index = index_.at(static_cast<u32>(actor.id));
        row.placement = docked(index)                                ? CanvasPlacement::Docked
                        : !transform_parent(actor) && identity_pose(actor) ? CanvasPlacement::Unplaced
                                                                     : CanvasPlacement::World;
        row.world = render::affine_from_trs(actor.transform);
        if (transform == 0) return;
        if (const model::ComponentInstance* own = named_transform(actor, transform)) {
            row.world = pose_of(actor, *own);
            return;
        }
        const std::vector<std::pair<u32, const model::ComponentInstance*>>& carriers = transforms_named(transform);
        if (carriers.size() == 1) {
            row.world = pose_of(doc_.actors[carriers[0].first], *carriers[0].second);
            return;
        }
        issue(Severity::Warning, "CANVAS.TRANSFORM",
              "Canvas on actor " + actor_label(actor) + " names transform " + foundation::id_name(transform, foundation::IdKind::Object) + ", which " +
                  (carriers.empty() ? "no actor carries" : std::to_string(carriers.size()) + " actors carry") +
                  "; it is drawn at the actor's own pose",
              actor);
    }

    // §8.1 rule 1: the actor or an ancestor carries a view-docking component. Cycle-safe: the walk stops after
    // as many steps as there are actors, and every actor on the walk shares the verdict.
    bool docked(u32 start) {
        std::vector<u32> walk;
        u32  at = start;
        bool verdict = false;
        for (std::size_t steps = 0; steps <= doc_.actors.size(); ++steps) {
            if (docked_[at] != kUnknown) {
                verdict = docked_[at] == 1;
                break;
            }
            walk.push_back(at);
            const model::Actor& actor = doc_.actors[at];
            if (carries_docking(actor)) {
                verdict = true;
                break;
            }
            const auto parent = actor.parent ? index_.find(static_cast<u32>(*actor.parent)) : index_.end();
            if (parent == index_.end()) break;
            at = parent->second;
        }
        for (u32 a : walk) docked_[a] = verdict ? 1 : 0;
        return verdict;
    }

    bool carries_docking(const model::Actor& actor) {
        if (carried_docking_.contains(static_cast<u64>(actor.nodeid))) return true;
        for (const model::ComponentInstance& c : actor.components) {
            const u64 key = static_cast<u64>(c.system);
            auto it = docking_system_.find(key);
            if (it == docking_system_.end()) {
                const std::string_view type = gizmo_type_name(c.system);
                bool hit = false;
                for (std::string_view stem : kViewDockingStems) hit = hit || type.starts_with(stem);
                it = docking_system_.emplace(key, hit).first;
            }
            if (it->second) return true;
        }
        return false;
    }

    // §8.1 rule 2 asks whether something places the actor: its own CTransform's parentxf naming an actor of the
    // level. An actor-table parent alone does not move the transform (dyson's HUD under a script actor).
    bool transform_parent(const model::Actor& actor) {
        const model::ComponentInstance* own = own_transform(actor);
        const u64 parent = own != nullptr ? symbol_of(*own, kParentTransform) : 0;
        if (parent == 0 || parent == static_cast<u64>(actor.nodeid)) return false;
        if (by_nodeid_.empty()) {
            by_nodeid_.reserve(doc_.actors.size());
            for (std::size_t i = 0; i < doc_.actors.size(); ++i) by_nodeid_.emplace(static_cast<u64>(doc_.actors[i].nodeid), static_cast<u32>(i));
        }
        return by_nodeid_.contains(parent);
    }

    static const model::ComponentInstance* named_transform(const model::Actor& actor, u64 name) noexcept {
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system == systems().transform && static_cast<u64>(c.instance_name) == name) return &c;
        }
        return nullptr;
    }

    const std::vector<std::pair<u32, const model::ComponentInstance*>>& transforms_named(u64 name) {
        if (!transform_index_built_) {
            transform_index_built_ = true;
            for (std::size_t i = 0; i < doc_.actors.size(); ++i) {
                for (const model::ComponentInstance& c : doc_.actors[i].components) {
                    if (c.system == systems().transform) transform_index_[static_cast<u64>(c.instance_name)].emplace_back(static_cast<u32>(i), &c);
                }
            }
        }
        static const std::vector<std::pair<u32, const model::ComponentInstance*>> none;
        const auto it = transform_index_.find(name);
        return it == transform_index_.end() ? none : it->second;
    }

    // The actor's own CTransform is its world pose; another row on it is placed relative to that pose.
    static render::Affine pose_of(const model::Actor& carrier, const model::ComponentInstance& transform) {
        const render::Affine world = render::affine_from_trs(carrier.transform);
        if (&transform == own_transform(carrier)) return world;
        return render::affine_mul(world, render::affine_from_trs(local_pose(transform)));
    }

    void check_shared_model(const model::Actor& actor, const model::ComponentInstance& shared) {
        const u64 model = symbol_of(shared, kSharedModel);
        for (const model::ComponentInstance& c : actor.components) {
            if (systems().is_model(c.system) && (model == 0 || static_cast<u64>(c.instance_name) == model)) return;
        }
        issue(Severity::Warning, "CANVAS.SHARED_MODEL",
              "Shared canvas on actor " + actor_label(actor) + " has no model to draw on" + (model != 0 ? " (" + foundation::id_name(model, foundation::IdKind::Model) + ")" : ""), actor);
    }

    void resolve_shared() {
        if (out_.shared.empty()) return;
        if (by_nodeid_.empty()) {
            by_nodeid_.reserve(doc_.actors.size());
            for (std::size_t i = 0; i < doc_.actors.size(); ++i) by_nodeid_.emplace(static_cast<u64>(doc_.actors[i].nodeid), static_cast<u32>(i));
        }
        const std::unordered_map<u64, u32>& by_nodeid = by_nodeid_;
        for (std::size_t i = 0; i < out_.shared.size(); ++i) {
            SharedCanvasRow& shared = out_.shared[i];
            const model::Actor* host = &doc_.actors[index_.at(static_cast<u32>(shared.actor))];
            const u64  nodeid = symbol_of(*shared_[i], kSharedSourceActor);
            const auto found = nodeid != 0 ? by_nodeid.find(nodeid) : by_nodeid.end();
            const model::Actor* source = found != by_nodeid.end() ? &doc_.actors[found->second] : nullptr;
            if (source == nullptr) {
                issue(Severity::Warning, "CANVAS.SHARED_SOURCE",
                      "Shared canvas on actor " + actor_label(*host) + " names actor " + foundation::id_name(nodeid, foundation::IdKind::Actor) + ", which is not in this level", *host);
                continue;
            }
            shared.source = source->id;
            // An unset canvasui names the source actor's first canvas.
            if (const auto range = actor_rows_.find(static_cast<u32>(source->id)); range != actor_rows_.end()) {
                for (u32 r = range->second.first; r < range->second.second && !shared.source_row; ++r) {
                    if (shared.source_component == 0 || row_names_[r] == shared.source_component) shared.source_row = r;
                }
            }
            if (!shared.source_row) {
                issue(Severity::Warning, "CANVAS.SHARED_SOURCE",
                      "Shared canvas on actor " + actor_label(*host) + " names canvas " + foundation::id_name(shared.source_component, foundation::IdKind::Object) +
                          " of actor " + actor_label(*source) + ", which that actor does not carry",
                      *host);
            }
        }
    }

    void collect_distinct() {
        std::unordered_set<u64> seen;
        for (int pass = 0; pass < 2; ++pass) {
            for (const CanvasRow& row : out_.rows) {
                const bool first_pass = row.mode == CanvasMode::Override || row.placement == CanvasPlacement::World;
                if (row.canvas == 0 || first_pass != (pass == 0)) continue;
                if (seen.insert(row.canvas).second) out_.distinct.push_back(row.canvas);
            }
        }
    }

    void issue(Severity severity, const char* code, std::string message, const model::Actor& actor) {
        out_.issues.push_back({severity, code, std::move(message), actor_label(actor), {}});
    }

    const model::Document&               doc_;
    const CanvasAssetExists*             exists_;
    std::unordered_map<u32, u32>         index_;   // ActorId value -> index in doc.actors
    std::vector<u8>                      docked_;
    std::unordered_map<u64, bool>        docking_system_;
    std::unordered_set<u64>              carried_docking_;
    std::unordered_map<u64, u32>         by_nodeid_;   // built on first use
    bool                                 transform_index_built_{};
    std::unordered_map<u64, std::vector<std::pair<u32, const model::ComponentInstance*>>> transform_index_;
    std::vector<u64>                     row_names_;   // parallel to out_.rows: the CCanvasUICR component's name
    std::unordered_map<u32, std::pair<u32, u32>> actor_rows_;   // ActorId value -> [first, end) of its rows
    std::vector<const model::ComponentInstance*> shared_;   // parallel to out_.shared
    CanvasRowSet                         out_;
};

}  // namespace

CanvasRowSet canvas_rows(const model::Document& doc) { return Builder(doc, nullptr).run(); }

CanvasRowSet canvas_rows(const model::Document& doc, const CanvasRowsInputs& inputs) { return Builder(doc, &inputs).run(); }

std::vector<u64> carried_view_docking_actors(const model::CarriedSet& carried, const CarriedRead& read) {
    std::vector<u64> actors;
    std::vector<u8>  bytes;
    for (const model::CarriedFile& file : carried.files) {
        bool docking = false;
        for (std::string_view stem : kViewDockingStems) docking = docking || std::string_view(file.type_name).starts_with(stem);
        if (!docking || !read(file, bytes) || bytes.size() < 56) continue;
        u64 size = 0, rows = 0;
        std::memcpy(&size, bytes.data() + 8, sizeof size);
        std::memcpy(&rows, bytes.data() + 40, sizeof rows);
        if (rows == 0 || size % rows != 0 || size / rows < 16 || 56 + size > bytes.size()) continue;
        const u64 stride = size / rows;
        for (u64 r = 0; r < rows; ++r) {
            u64 nodeid = 0;
            std::memcpy(&nodeid, bytes.data() + 56 + r * stride + 8, sizeof nodeid);
            actors.push_back(nodeid);
        }
    }
    return actors;
}

std::vector<PointerMeshRow> carried_pointer_meshes(const model::CarriedSet& carried, const CarriedRead& read) {
    constexpr u64 kRowBytes = 80;
    std::vector<PointerMeshRow> meshes;
    std::vector<u8>             bytes;
    for (const model::CarriedFile& file : carried.files) {
        if (!std::string_view(file.type_name).starts_with("CR15PointerMeshCR") || !read(file, bytes) || bytes.size() < 56) continue;
        u64 size = 0, rows = 0;
        std::memcpy(&size, bytes.data() + 8, sizeof size);
        std::memcpy(&rows, bytes.data() + 40, sizeof rows);
        if (rows == 0 || size % rows != 0 || size / rows < kRowBytes || 56 + size > bytes.size()) continue;
        const u64 stride = size / rows;
        for (u64 r = 0; r < rows; ++r) {
            const u8*      at = bytes.data() + 56 + r * stride;
            PointerMeshRow m;
            std::memcpy(&m.actor, at + 8, sizeof m.actor);
            std::memcpy(&m.width, at + 32, sizeof m.width);
            std::memcpy(&m.height, at + 36, sizeof m.height);
            std::memcpy(&m.angle_deg, at + 40, sizeof m.angle_deg);
            std::memcpy(&m.planes, at + 44, sizeof m.planes);
            std::memcpy(m.pivot, at + 52, sizeof m.pivot);
            std::memcpy(&m.texture, at + 72, sizeof m.texture);
            meshes.push_back(m);
        }
    }
    return meshes;
}

std::vector<PointerMeshRow> pointer_meshes(const model::Document& doc) {
    static const CsNameHash mesh_system = system_named("CR15PointerMeshCRWin10");
    constexpr FieldId kWidth{21}, kHeight{22}, kAngle{23}, kPlanes{24}, kPivotX{26}, kPivotY{27}, kOverrideTexture{30};
    std::vector<PointerMeshRow> meshes;
    for (const model::Actor& actor : doc.actors)
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != mesh_system) continue;
            const model::FieldValue* planes = field_of(c, kPlanes);
            const u32*               count = planes != nullptr ? std::get_if<u32>(&planes->v) : nullptr;
            meshes.push_back({static_cast<u64>(actor.nodeid), f32_of(c, kWidth), f32_of(c, kHeight), f32_of(c, kAngle), count != nullptr ? *count : 0,
                              {f32_of(c, kPivotX), f32_of(c, kPivotY)}, symbol_of(c, kOverrideTexture)});
        }
    return meshes;
}

std::vector<KioskPageRow> kiosk_pages(const model::Document& doc) {
    static const CsNameHash   page_system = system_named("CR15UIPage2CRWin10");
    std::vector<KioskPageRow> pages;
    const auto actors_in = [](const model::ComponentInstance& page, std::string_view list, std::string_view leaf) {
        std::vector<u64> actors;
        const Result<model::NestedTable> table = model::read_nested(page, list);
        if (!table.ok()) return actors;
        for (const model::NestedRow& row : table.value().rows)
            for (const auto& [name, value] : row.leaves) {
                if (name != leaf) continue;
                if (const Symbol64* symbol = std::get_if<Symbol64>(&value.v)) actors.push_back(static_cast<u64>(*symbol));
                else if (const u64* word = std::get_if<u64>(&value.v)) actors.push_back(*word);
            }
        return actors;
    };
    for (const model::Actor& actor : doc.actors)
        for (const model::ComponentInstance& c : actor.components)
            if (c.system == page_system)
                pages.push_back({static_cast<u64>(actor.nodeid), actors_in(c, "elements", "widget.name"), actors_in(c, "exclusivepages", "name"),
                                 actors_in(c, "externaltargetpages", "name"), opens_own_page(actor)});
    return pages;
}

}  // namespace echo::ui
