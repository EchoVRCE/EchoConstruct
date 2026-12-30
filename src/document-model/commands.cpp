#include <echo/document-model/commands.hpp>
#include <echo/foundation/work_counters.hpp>

#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/doc_index.hpp>
#include <echo/document-model/slot_shift.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace echo::model {
namespace {

// A coalesce key must be equal for two edits of the SAME field and different for any other pair.
// Mixing the three ids through rad_hash's avalanche is cheaper than a hash_combine chain and reuses
// the one hash this project already trusts.
CommandId field_key(ActorId actor, CsNameHash system, Symbol64 instance, FieldId field) noexcept {
    u64 h = static_cast<u64>(instance) ^ (static_cast<u64>(system) * 0xC2B2AE3D27D4EB4Full);
    h ^= static_cast<u64>(actor) * 0x9E3779B97F4A7C15ull;
    h ^= (static_cast<u64>(field) + 0x165667B19E3779F9ull) << 17;
    h |= 1ull;   // 0 means "never merge", so a real key may not be 0
    return CommandId{h};
}

std::size_t value_bytes(const FieldValue& v) noexcept {
    if (const auto* raw = std::get_if<std::vector<u8>>(&v.v)) return raw->size();
    return 0;
}

template <class T>
std::size_t elements(const std::vector<T>& v) noexcept {
    return v.size() * sizeof(T);
}

// What a body costs the undo stack. Every alternative is weighed: a body reported as `sizeof` alone
// is a mesh riding in the undo stack for free, and `undo_bytes()` is the only number anyone has to
// judge that stack by. The walk is one level deep, which is stated because the interface asks for
// an APPROXIMATION and this is where the approximation lives.
std::size_t fragment_bytes(const ModelFragment& body) noexcept {
    if (const auto* p = std::get_if<MeshBody>(&body)) {
        return elements(p->positions) + elements(p->normals) + elements(p->tangents)
             + elements(p->uv0) + elements(p->uv1_lightmap) + elements(p->colors_rgba8)
             + elements(p->indices) + elements(p->submeshes);
    }
    if (const auto* p = std::get_if<MaterialBody>(&body)) {
        return elements(p->bindings) + elements(p->scalar_params) + elements(p->params) + elements(p->stock_textures);
    }
    if (const auto* p = std::get_if<TextureBody>(&body)) {
        std::size_t n = elements(p->mips);
        for (const TextureMip& mip : p->mips) n += mip.blocks.size();
        return n;
    }
    if (const auto* p = std::get_if<ShaderSetBody>(&body)) {
        std::size_t n = elements(p->inputs);
        for (const ShaderStage& stage : p->stages) n += stage.bytecode.size();
        return n;
    }
    if (const auto* p = std::get_if<SoundBankBody>(&body)) return p->payload.size();
    if (std::get_if<SoundEventBody>(&body) != nullptr) return 0;
    if (const auto* p = std::get_if<FontBody>(&body)) return p->payload.size();
    if (const auto* p = std::get_if<LanguageTableBody>(&body)) {
        std::size_t n = elements(p->strings);
        for (const auto& row : p->strings) n += row.second.size();
        return n;
    }
    if (const auto* p = std::get_if<std::shared_ptr<ScriptGraphBody>>(&body)) {
        if (*p == nullptr) return 0;
        const script::GraphIR& ir = (*p)->ir;
        std::size_t n = ir.asset.size() + elements(ir.nodes) + elements(ir.transitions)
             + elements(ir.variables) + elements(ir.functions) + elements(ir.attachments)
             + elements(ir.data_edges) + elements(ir.variable_port_edges)
             + elements(ir.variable_writes) + elements(ir.literal_bindings)
             + elements(ir.derived_bindings) + elements(ir.expression_roots) + elements(ir.accessor_orders);
        for (const auto& [key, bytes] : ir.literal_pool) n += sizeof(key) + bytes.size();
        return n;
    }
    if (const auto* p = std::get_if<UICanvasBody>(&body)) return p->raw.size();
    if (const auto* p = std::get_if<ParticleBody>(&body)) return p->raw.size();
    if (const auto* p = std::get_if<SkeletonBody>(&body)) return p->raw.size();
    if (const auto* p = std::get_if<AnimSetBody>(&body)) return p->raw.size();
    if (const auto* p = std::get_if<ProbeSetBody>(&body)) return elements(p->placements);
    if (const auto* p = std::get_if<LightingIntentBody>(&body)) {
        return elements(p->volumes) + elements(p->lights);
    }
    if (std::get_if<CollisionIntentBody>(&body) != nullptr) return 0;
    if (const auto* p = std::get_if<NavIntentBody>(&body)) {
        return elements(p->exclusionvolumes) + elements(p->blockingvolumes);
    }
    if (const auto* p = std::get_if<PostProcessBody>(&body)) return p->raw.size();
    if (const auto* p = std::get_if<MaterialEditBody>(&body)) {
        return elements(p->params) + elements(p->textures) + elements(p->stock_textures) + elements(p->texture_tints);
    }
    if (const auto* p = std::get_if<ParticleEffectEditBody>(&body)) {
        return elements(p->textures) + elements(p->graphs) + elements(p->defaults) + elements(p->emitters);
    }
    if (const auto* p = std::get_if<ModelEditBody>(&body)) {
        std::size_t n = elements(p->kept) + elements(p->materials) + elements(p->colour0_map) + elements(p->cuts);
        for (const std::vector<KeptRange>& row : p->kept) n += elements(row);
        return n;
    }
    const OpaqueBody& opaque = std::get<OpaqueBody>(body);
    std::size_t n = elements(opaque.fields);
    for (const OpaqueRawField& field : opaque.fields) n += field.bytes.size();
    return n;
}

}  // namespace

SetFieldCommand::SetFieldCommand(ActorId actor, CsNameHash system, Symbol64 instance, FieldId field,
                                 FieldValue next, FieldValue previous, std::string label)
    : actor_(actor),
      system_(system),
      instance_(instance),
      field_(field),
      next_(std::move(next)),
      previous_(std::move(previous)),
      label_(std::move(label)) {}

void SetFieldCommand::apply(DocumentEditor& editor) {
    editor.set_field(actor_, system_, instance_, field_, next_);
}

void SetFieldCommand::revert(DocumentEditor& editor) {
    editor.set_field(actor_, system_, instance_, field_, previous_);
}

std::string SetFieldCommand::label() const { return label_; }

CommandId SetFieldCommand::coalesce_key() const {
    return field_key(actor_, system_, instance_, field_);
}

std::size_t SetFieldCommand::approx_bytes() const {
    return sizeof(*this) + label_.size() + value_bytes(next_) + value_bytes(previous_);
}

SetResourceBodyCommand::SetResourceBodyCommand(ResourceId resource, ModelFragment next,
                                               ModelFragment previous, std::string label)
    : resource_(resource),
      next_(std::move(next)),
      previous_(std::move(previous)),
      label_(std::move(label)) {}

void SetResourceBodyCommand::apply(DocumentEditor& editor) {
    editor.set_resource_body(resource_, next_);
}

void SetResourceBodyCommand::revert(DocumentEditor& editor) {
    editor.set_resource_body(resource_, previous_);
}

std::string SetResourceBodyCommand::label() const { return label_; }

CommandId SetResourceBodyCommand::coalesce_key() const {
    // ★ THE LABEL IS PART OF THE KEY, AND IT HAS TO BE. A body is set as a UNIT, so keying on the
    //   resource alone would merge an exposure edit and a fog edit into one undo entry: two
    //   deliberate changes, one Ctrl+Z. The label names the property the caller is editing, so
    //   retyping the same one coalesces (as a drag does) and a different one does not. It rides in
    //   the journal payload already, so a rebound command groups exactly as the live one did.
    u64 h = static_cast<u64>(rad_hash(label_));
    h ^= static_cast<u64>(resource_) * 0x9E3779B97F4A7C15ull;
    h |= 1ull;   // 0 means "never merge", so a real key may not be 0
    return CommandId{h};
}

std::size_t SetResourceBodyCommand::approx_bytes() const {
    return sizeof(*this) + label_.size() + fragment_bytes(next_) + fragment_bytes(previous_);
}

SetActorTransformCommand::SetActorTransformCommand(ActorId actor, const Trs& next,
                                                   const Trs& previous)
    : actor_(actor), next_(next), previous_(previous) {}

void SetActorTransformCommand::apply(DocumentEditor& editor) {
    editor.set_actor_transform(actor_, next_);
}

void SetActorTransformCommand::revert(DocumentEditor& editor) {
    editor.set_actor_transform(actor_, previous_);
}

// Turning or scaling several objects also moves them, so a move is what is left.
std::string SetActorTransformCommand::label() const {
    const auto &a = previous_, &b = next_;
    if (a.rot.x != b.rot.x || a.rot.y != b.rot.y || a.rot.z != b.rot.z || a.rot.w != b.rot.w) return "Turn object";
    if (a.scale.x != b.scale.x || a.scale.y != b.scale.y || a.scale.z != b.scale.z) return "Scale object";
    return "Move object";
}

CommandId SetActorTransformCommand::coalesce_key() const {
    // One key per actor: a gizmo drag is one undo entry, and two different actors never merge.
    return CommandId{(static_cast<u64>(actor_) * 0x9E3779B97F4A7C15ull) | 1ull};
}

std::size_t SetActorTransformCommand::approx_bytes() const { return sizeof(*this); }

namespace {

std::optional<u32> u32_field(const ComponentInstance& comp, FieldId field) noexcept {
    for (const auto& [id, value] : comp.fields) {
        if (id != field) continue;
        if (const u32* v = std::get_if<u32>(&value.v)) return *v;
        return std::nullopt;
    }
    return std::nullopt;
}

FieldValue u32_value(u32 v) {
    FieldValue value;
    value.kind = registry::ValueKind::U32;
    value.v = v;
    return value;
}

// `taken` is sorted. A value in the compacted numbering moves past every slot an entering item
// takes at or below it; a surviving value moves down by the number of freed slots below it.
u32 shift_up(u32 value, const std::vector<u32>& taken) noexcept {
    for (u32 slot : taken) {
        if (slot > value) break;
        ++value;
    }
    return value;
}

u32 shift_down(u32 value, const std::vector<u32>& freed) noexcept {
    const auto below = std::lower_bound(freed.begin(), freed.end(), value) - freed.begin();
    return value - static_cast<u32>(below);
}

bool is_actor_slot(const ComponentInstance& comp, const SlotKeys& keys) noexcept {
    return comp.system == keys.actor_system && comp.instance_name == keys.actor_instance;
}

struct SlotSets {
    std::vector<u32>                          actors;
    std::unordered_map<u64, std::vector<u32>> rows;   // by component system
};

SlotSets slots_of(const std::vector<ActorImage>& images, const SlotKeys& keys) {
    SlotSets sets;
    for (const ActorImage& image : images) {
        for (const ComponentInstance& comp : image.components) {
            const std::optional<u32> slot = u32_field(comp, keys.slot_field);
            if (!slot) continue;
            if (is_actor_slot(comp, keys)) {
                sets.actors.push_back(*slot);
            } else {
                sets.rows[static_cast<u64>(comp.system)].push_back(*slot);
            }
        }
    }
    std::sort(sets.actors.begin(), sets.actors.end());
    for (auto& [system, slots] : sets.rows) std::sort(slots.begin(), slots.end());
    return sets;
}

bool same_keys(const SlotKeys& a, const SlotKeys& b) noexcept {
    return a.actor_system == b.actor_system && a.actor_instance == b.actor_instance && a.slot_field == b.slot_field;
}

// Through the bound index: only the slots at or past each system's first moved slot are visited. With
// emit_slot_shifts, each system is one shift_slots and one SlotsShifted delta. Without it, the writes are
// today's, in today's order (document position, then component), so the stack folds them into the same
// ComponentChanged per renumbered actor.
bool renumber_through_index(DocumentEditor& editor, const Document& doc, const SlotSets& sets, const SlotKeys& keys,
                            bool up) {
    const DocIndex* index = CommandStack::synced_index(editor);
    if (index == nullptr || !same_keys(doc_index_keys().slots, keys)) return false;
    if (emit_slot_shifts() && !perf::mutant("renumber_per_actor_events")) {
        if (!sets.actors.empty()) editor.shift_slots(SlotShift{CsNameHash{}, true, up, sets.actors, sets.actors.front()});
        for (const auto& [system, moved] : sets.rows) {
            if (!moved.empty()) editor.shift_slots(SlotShift{static_cast<CsNameHash>(system), false, up, moved, moved.front()});
        }
        return true;
    }
    struct SlotWrite {
        std::size_t position;
        u32         component;
        ActorId     actor;
        CsNameHash  system;
        Symbol64    instance;
        u32         next;
    };
    std::vector<SlotWrite> writes;
    const auto collect = [&](std::span<const SlotRef> refs, const std::vector<u32>& moved) {
        for (const SlotRef& ref : refs) {
            const std::optional<std::size_t> position = index->position(ref.actor);
            if (!position) continue;
            const ComponentInstance& comp = doc.actors[*position].components[ref.component];
            const std::optional<u32> slot = u32_field(comp, keys.slot_field);
            if (!slot) continue;
            const u32 next = up ? shift_up(*slot, moved) : shift_down(*slot, moved);
            if (next != *slot) writes.push_back({*position, ref.component, ref.actor, comp.system, comp.instance_name, next});
        }
    };
    if (!sets.actors.empty()) collect(index->actor_slots_from(sets.actors.front()), sets.actors);
    for (const auto& [system, moved] : sets.rows) {
        if (!moved.empty()) collect(index->slots_from(static_cast<CsNameHash>(system), moved.front()), moved);
    }
    std::sort(writes.begin(), writes.end(), [](const SlotWrite& a, const SlotWrite& b) {
        return a.position != b.position ? a.position < b.position : a.component < b.component;
    });
    for (const SlotWrite& w : writes) editor.set_field(w.actor, w.system, w.instance, keys.slot_field, u32_value(w.next));
    return true;
}

// One pass over the document. An actor's slot writes are consecutive, so the stack folds them into
// one ComponentChanged per renumbered actor.
void renumber(DocumentEditor& editor, const Document& doc, const SlotSets& sets,
              const SlotKeys& keys, bool up) {
    if (renumber_through_index(editor, doc, sets, keys, up)) return;
    perf::counters().actors_scanned += doc.actors.size();
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        const Actor& actor = doc.actors[i];
        for (const ComponentInstance& comp : actor.components) {
            const std::optional<u32> slot = u32_field(comp, keys.slot_field);
            if (!slot) continue;
            const std::vector<u32>* moved = nullptr;
            if (is_actor_slot(comp, keys)) {
                moved = &sets.actors;
            } else if (auto it = sets.rows.find(static_cast<u64>(comp.system)); it != sets.rows.end()) {
                moved = &it->second;
            }
            if (moved == nullptr || moved->empty()) continue;
            const u32 next = up ? shift_up(*slot, *moved) : shift_down(*slot, *moved);
            if (next != *slot) {
                editor.set_field(actor.id, comp.system, comp.instance_name, keys.slot_field,
                                 u32_value(next));
            }
        }
    }
}

std::unordered_map<u64, ActorId> ids_by_nodeid(const Document& doc) {
    std::unordered_map<u64, ActorId> ids;
    ids.reserve(doc.actors.size());
    for (const Actor& actor : doc.actors) ids.emplace(static_cast<u64>(actor.nodeid), actor.id);
    return ids;
}

ActorId lookup(const std::unordered_map<u64, ActorId>& ids, ActorNameHash nodeid) {
    const auto it = ids.find(static_cast<u64>(nodeid));
    return it == ids.end() ? ActorId{0} : it->second;
}

std::size_t component_bytes(const ComponentInstance& comp) noexcept {
    std::size_t n = sizeof comp + comp.fields.size() * sizeof(std::pair<FieldId, FieldValue>);
    for (const auto& entry : comp.fields) n += value_bytes(entry.second);
    return n;
}

std::size_t scene_bytes(const ActorImage& image) noexcept {
    std::size_t n = 0;
    for (const ScenePropRow& row : image.scene_rows) n += sizeof row + row.bytes.size();
    if (image.scene_node) {
        for (const SceneShape& shape : image.scene_node->shapes) {
            n += sizeof shape + shape.geometry.size() + shape.shape_list_entry.size();
        }
    }
    return n;
}

}  // namespace

ActorSetCommand::ActorSetCommand(Direction direction,
                                 std::vector<ActorImage> images, SlotKeys keys,
                                 std::vector<FieldPatch> fields, std::vector<BodyPatch> bodies,
                                 std::string label)
    : direction_(direction),
      images_(std::move(images)),
      keys_(keys),
      fields_(std::move(fields)),
      bodies_(std::move(bodies)),
      label_(std::move(label)) {}

void ActorSetCommand::apply(DocumentEditor& editor) {
    if (direction_ == Direction::Insert) {
        enter(editor);
        patch(editor, true);
    } else {
        patch(editor, true);
        leave(editor);
    }
}

void ActorSetCommand::revert(DocumentEditor& editor) {
    if (direction_ == Direction::Insert) {
        patch(editor, false);
        leave(editor);
    } else {
        enter(editor);
        patch(editor, false);
    }
}

void ActorSetCommand::enter(DocumentEditor& editor) {
    const Document& doc = CommandStack::document_of(editor);
    renumber(editor, doc, slots_of(images_, keys_), keys_, true);

    // Undo of a removal is an exact inverse: re-inserting in reverse removal order at the index each
    // actor was taken from rebuilds the list as it was, and the list order is document state.
    const bool reinsert = removed_at_.size() == images_.size();
    for (std::size_t n = images_.size(); n-- > 0;) {
        const std::size_t i = reinsert ? n : images_.size() - 1 - n;
        ActorImage& image = images_[i];
        // An actor comes back under the id it had, so the selection, the renderer and older
        // commands keep addressing it. A reopened project may have given that id to another actor.
        if (static_cast<u32>(image.id) != 0 && editor.actor(image.id) == nullptr) {
            editor.restore_actor(image.id, image.nodeid,
                                 reinsert ? std::optional<std::size_t>(removed_at_[i]) : std::nullopt);
        } else {
            image.id = editor.create_actor(image.nodeid);
        }
    }
    removed_at_.clear();
    for (ActorImage& image : images_) {
        if (!image.name.empty()) editor.set_actor_name(image.id, image.name);
        editor.set_actor_transform(image.id, image.transform);
        if (!image.visible) editor.set_actor_visible(image.id, false);
        if (!image.scene_rows.empty()) editor.set_actor_scene_rows(image.id, image.scene_rows);
        if (image.scene_node) editor.set_actor_scene_node(image.id, image.scene_node);
        for (const ComponentInstance& comp : image.components) {
            editor.create_component(image.id, comp.system, comp.instance_name);
            for (const auto& [field, value] : comp.fields) {
                editor.set_field(image.id, comp.system, comp.instance_name, field, value);
            }
        }
    }

    if (const DocIndex* index = CommandStack::synced_index(editor)) {
        for (const ActorImage& image : images_) {
            if (image.parent) editor.set_actor_parent(image.id, index->by_nodeid(*image.parent).value_or(ActorId{0}));
        }
        return;
    }
    const std::unordered_map<u64, ActorId> ids = ids_by_nodeid(doc);
    for (const ActorImage& image : images_) {
        if (image.parent) editor.set_actor_parent(image.id, lookup(ids, *image.parent));
    }
}

void ActorSetCommand::leave(DocumentEditor& editor) {
    const Document& doc = CommandStack::document_of(editor);
    removed_at_.clear();
    if (const DocIndex* index = CommandStack::synced_index(editor)) {
        // Every id is resolved before the first removal, as the map below resolves them.
        for (ActorImage& image : images_) image.id = index->by_nodeid(image.nodeid).value_or(ActorId{0});
        removed_at_.reserve(images_.size());
        for (ActorImage& image : images_) {
            removed_at_.push_back(index->position(image.id).value_or(doc.actors.size()));
            editor.remove_actor(image.id);
        }
        renumber(editor, doc, slots_of(images_, keys_), keys_, false);
        return;
    }
    const std::unordered_map<u64, ActorId> ids = ids_by_nodeid(doc);
    removed_at_.reserve(images_.size());
    for (ActorImage& image : images_) {
        image.id = lookup(ids, image.nodeid);
        const auto at = std::find_if(doc.actors.begin(), doc.actors.end(),
                                     [&](const Actor& a) { return a.id == image.id; });
        removed_at_.push_back(static_cast<std::size_t>(at - doc.actors.begin()));
        editor.remove_actor(image.id);
    }
    renumber(editor, doc, slots_of(images_, keys_), keys_, false);
}

namespace {

constexpr std::size_t kAnchorBytes = 32;
constexpr std::size_t kMinMatch = 64;   // a shorter common run costs more as two splices than as bytes
constexpr std::size_t kCandidatesPerWindow = 4;
constexpr u64         kHashBase = 0x100000001b3ull;

u64 window_hash(const u8* p) noexcept {
    u64 h = 0;
    for (std::size_t i = 0; i < kAnchorBytes; ++i) h = h * kHashBase + p[i];
    return h;
}

u64 leading_weight() noexcept {
    u64 w = 1;
    for (std::size_t i = 1; i < kAnchorBytes; ++i) w *= kHashBase;
    return w;
}

// Bodies run to megabytes, so the common ends are compared eight bytes at a time.
std::size_t common_prefix(const u8* a, const u8* b, std::size_t n) noexcept {
    std::size_t i = 0;
    for (u64 x, y; i + 8 <= n; i += 8) {
        std::memcpy(&x, a + i, 8);
        std::memcpy(&y, b + i, 8);
        if (x != y) break;
    }
    while (i < n && a[i] == b[i]) ++i;
    return i;
}

std::size_t common_suffix(const u8* a_end, const u8* b_end, std::size_t n) noexcept {
    std::size_t i = 0;
    for (u64 x, y; i + 8 <= n; i += 8) {
        std::memcpy(&x, a_end - i - 8, 8);
        std::memcpy(&y, b_end - i - 8, 8);
        if (x != y) break;
    }
    while (i < n && *(a_end - i - 1) == *(b_end - i - 1)) ++i;
    return i;
}

bool same_shape(const OpaqueBody& a, const OpaqueBody& b) {
    return a.layout == b.layout
           && std::ranges::equal(a.fields, b.fields, [](const OpaqueRawField& x, const OpaqueRawField& y) {
                  return x.id == y.id && x.kind == y.kind;
              });
}

}  // namespace

u64 field_hash(std::span<const u8> bytes) noexcept {
    perf::counters().bytes_hashed += bytes.size();
    constexpr u64 kPrime = 0x9E3779B97F4A7C15ull;
    u64         h = 0xCBF29CE484222325ull ^ bytes.size();
    std::size_t i = 0;
    for (; i + 8 <= bytes.size(); i += 8) {
        u64 word;
        std::memcpy(&word, bytes.data() + i, 8);
        h = (h ^ word) * kPrime;
        h ^= h >> 29;
    }
    for (; i < bytes.size(); ++i) h = (h ^ bytes[i]) * kPrime;
    return h ^ (h >> 32);
}

// A common prefix and suffix are copies; the middle of `target` is matched against `kAnchorBytes`
// windows of the source's middle at aligned offsets, wherever they lie, and what matches nothing is
// literal. A table edit inserts, drops and reorders rows, so matches run long.
ByteDelta byte_delta(std::span<const u8> source, std::span<const u8> target) {
    perf::counters().bytes_diffed += source.size() + target.size();
    ByteDelta   delta;
    const auto  copy = [&](std::size_t from, std::size_t length) {
        if (length == 0) return;
        if (!delta.ops.empty() && delta.ops.back().from != kDeltaLiteral && delta.ops.back().from + delta.ops.back().length == from)
            delta.ops.back().length += length;
        else
            delta.ops.push_back({from, length});
    };
    const auto literal = [&](std::size_t from, std::size_t to) {
        if (from == to) return;
        delta.ops.push_back({kDeltaLiteral, to - from});
        delta.literals.insert(delta.literals.end(), target.begin() + static_cast<std::ptrdiff_t>(from), target.begin() + static_cast<std::ptrdiff_t>(to));
    };

    const std::size_t shorter = std::min(source.size(), target.size());
    const std::size_t head = common_prefix(source.data(), target.data(), shorter);
    const std::size_t tail = common_suffix(source.data() + source.size(), target.data() + target.size(), shorter - head);
    const std::size_t s_end = source.size() - tail;
    const std::size_t t_end = target.size() - tail;
    copy(0, head);

    std::vector<std::pair<u64, std::size_t>> anchors;   // (hash, offset), sorted for equal_range
    anchors.reserve((s_end - head) / kAnchorBytes);
    for (std::size_t p = head; p + kAnchorBytes <= s_end; p += kAnchorBytes) anchors.emplace_back(window_hash(source.data() + p), p);
    std::sort(anchors.begin(), anchors.end());

    const u64   weight = leading_weight();
    std::size_t pending = head;   // target bytes from here to j are not yet written
    std::size_t j = head;
    u64         h = 0;
    bool        hashed = false;
    while (!anchors.empty() && j + kAnchorBytes <= t_end) {
        if (!hashed) {
            h = window_hash(target.data() + j);
            hashed = true;
        }
        std::size_t best_from = 0, best_to = 0, best_length = 0;
        auto it = std::lower_bound(anchors.begin(), anchors.end(), std::pair<u64, std::size_t>{h, 0});
        for (std::size_t tried = 0; it != anchors.end() && it->first == h && tried < kCandidatesPerWindow; ++it, ++tried) {
            const std::size_t p = it->second;
            if (std::memcmp(source.data() + p, target.data() + j, kAnchorBytes) != 0) continue;
            std::size_t s0 = p;
            std::size_t t0 = j;
            while (s0 > head && t0 > pending && source[s0 - 1] == target[t0 - 1]) --s0, --t0;
            std::size_t s1 = p + kAnchorBytes;
            std::size_t t1 = j + kAnchorBytes;
            while (s1 < s_end && t1 < t_end && source[s1] == target[t1]) ++s1, ++t1;
            if (t1 - t0 > best_length) best_from = s0, best_to = t0, best_length = t1 - t0;
        }
        if (best_length >= kMinMatch) {
            literal(pending, best_to);
            copy(best_from, best_length);
            pending = best_to + best_length;
            j = pending;
            hashed = false;
            continue;
        }
        if (j + kAnchorBytes < t_end) h = (h - target[j] * weight) * kHashBase + target[j + kAnchorBytes];
        ++j;
    }
    literal(pending, t_end);
    copy(s_end, tail);
    return delta;
}

std::vector<FieldSplice> field_splices(u32 field_id, std::span<const u8> source, std::span<const u8> target) {
    const ByteDelta          delta = byte_delta(source, target);
    std::vector<FieldSplice> splices;
    std::vector<u8>          inserted;
    std::size_t              kept = 0;   // one past the last source byte that stays
    std::size_t              literal = 0;
    const auto splice_up_to = [&](std::size_t from) {
        if (inserted.empty() && from == kept) return;
        const std::span<const u8> erased = source.subspan(kept, from - kept);
        splices.push_back({field_id, kept, std::vector<u8>(erased.begin(), erased.end()), std::exchange(inserted, {})});
    };
    for (const DeltaOp& op : delta.ops) {
        const auto length = static_cast<std::size_t>(op.length);
        if (op.from == kDeltaLiteral) {
            const auto bytes = std::span<const u8>(delta.literals).subspan(literal, length);
            inserted.insert(inserted.end(), bytes.begin(), bytes.end());
            literal += length;
        } else if (op.from < kept) {   // bytes that moved forward are written again
            const auto bytes = source.subspan(static_cast<std::size_t>(op.from), length);
            inserted.insert(inserted.end(), bytes.begin(), bytes.end());
        } else {
            splice_up_to(static_cast<std::size_t>(op.from));
            kept = static_cast<std::size_t>(op.from) + length;
        }
    }
    splice_up_to(source.size());
    std::ranges::reverse(splices);
    return splices;
}

void compact_body_patches(std::vector<BodyPatch>& patches) {
    perf::PhaseScope phase(perf::Phase::compact_body_patches);
    ++perf::counters().compactions;
    for (BodyPatch& p : patches) {
        if (p.spliced || p.creates || p.removes) continue;
        const auto sharing = std::ranges::count_if(patches, [&](const BodyPatch& q) { return q.kind == p.kind && q.name == p.name; });
        const auto* before = std::get_if<OpaqueBody>(&p.before);
        const auto* after = std::get_if<OpaqueBody>(&p.after);
        if (sharing != 1 || before == nullptr || after == nullptr || !same_shape(*before, *after)) continue;
        std::vector<FieldDelta> fields;
        for (std::size_t i = 0; i < before->fields.size(); ++i) {
            const std::vector<u8>& from = before->fields[i].bytes;
            const std::vector<u8>& to = after->fields[i].bytes;
            if (from == to) continue;
            fields.push_back({static_cast<u32>(i), from.size(), to.size(), field_hash(from), field_hash(to), byte_delta(from, to),
                              byte_delta(to, from)});
        }
        p.splices = std::move(fields);
        p.spliced = true;
        p.before = ModelFragment{};
        p.after = ModelFragment{};
    }
}

void write_body_patch(DocumentEditor& editor, const Document& doc, const BodyPatch& p, bool forward) {
    ResourceId target{0};   // an absent resource is refused by the editor, with a diagnostic
    for (const Resource& r : doc.resources) {
        if (r.kind == p.kind && r.name == p.name) target = r.id;
    }
    if (p.native) {
        editor.edit_resource_fields(target, p, forward);
        return;
    }
    const bool absent_after = forward ? p.removes : p.creates;
    const bool absent_before = forward ? p.creates : p.removes;
    if (absent_after) {
        editor.remove_resource(target);
        return;
    }
    if (p.spliced) {
        editor.splice_resource_fields(target, p.splices, forward);
        return;
    }
    if (absent_before) target = editor.create_resource(p.kind, p.name);
    editor.set_resource_body(target, forward ? p.after : p.before);
}

void ActorSetCommand::patch(DocumentEditor& editor, bool forward) {
    if (fields_.empty() && bodies_.empty()) return;
    const DocIndex*                  index = fields_.empty() ? nullptr : CommandStack::synced_index(editor);
    std::unordered_map<u64, ActorId> ids;
    const Document&                  doc = CommandStack::document_of(editor);
    if (index == nullptr && !fields_.empty()) ids = ids_by_nodeid(doc);
    const auto write_field = [&](const FieldPatch& p) {
        const ActorId actor = index != nullptr ? index->by_nodeid(p.actor).value_or(ActorId{0}) : lookup(ids, p.actor);
        editor.set_field(actor, p.system, p.instance, p.field, forward ? p.after : p.before);
    };
    const auto write_body = [&](const BodyPatch& p) { write_body_patch(editor, doc, p, forward); };
    if (forward) {
        for (const FieldPatch& p : fields_) write_field(p);
        for (const BodyPatch& p : bodies_) write_body(p);
    } else {
        for (auto it = bodies_.rbegin(); it != bodies_.rend(); ++it) write_body(*it);
        for (auto it = fields_.rbegin(); it != fields_.rend(); ++it) write_field(*it);
    }
}

std::string ActorSetCommand::label() const { return label_; }

std::size_t ActorSetCommand::approx_bytes() const {
    std::size_t n = sizeof(*this) + label_.size();
    for (const ActorImage& image : images_) {
        n += sizeof image + image.name.size();
        for (const ComponentInstance& comp : image.components) n += component_bytes(comp);
        n += scene_bytes(image);
    }
    for (const FieldPatch& p : fields_) n += sizeof p + value_bytes(p.before) + value_bytes(p.after);
    for (const BodyPatch& p : bodies_) {
        n += sizeof p + fragment_bytes(p.before) + fragment_bytes(p.after);
        for (const FieldDelta& f : p.splices) {
            n += sizeof f + f.forward.literals.size() + f.backward.literals.size();
            n += (f.forward.ops.size() + f.backward.ops.size()) * sizeof(DeltaOp);
        }
    }
    return n;
}

ReparentCommand::ReparentCommand(std::vector<ParentChange> changes) : changes_(std::move(changes)) {}

void ReparentCommand::apply(DocumentEditor& editor) {
    for (const ParentChange& c : changes_) editor.set_actor_parent(c.actor, c.after);
}

void ReparentCommand::revert(DocumentEditor& editor) {
    for (auto it = changes_.rbegin(); it != changes_.rend(); ++it) {
        editor.set_actor_parent(it->actor, it->before);
    }
}

std::size_t ReparentCommand::approx_bytes() const {
    return sizeof(*this) + changes_.size() * sizeof(ParentChange);
}

CompoundCommand::CompoundCommand(std::vector<std::unique_ptr<Command>> parts, std::string label)
    : parts_(std::move(parts)), label_(std::move(label)) {}

void CompoundCommand::apply(DocumentEditor& editor) {
    for (const auto& part : parts_) part->apply(editor);
}

void CompoundCommand::revert(DocumentEditor& editor) {
    for (auto it = parts_.rbegin(); it != parts_.rend(); ++it) (*it)->revert(editor);
}

std::size_t CompoundCommand::approx_bytes() const {
    std::size_t n = sizeof(*this) + label_.size();
    for (const auto& part : parts_) n += part->approx_bytes();
    return n;
}

}  // namespace echo::model
