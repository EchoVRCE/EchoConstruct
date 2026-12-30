// The scene-node command kind, the scene carriage byte codec and the G9
// open-time migration (plan §4.2a G7, G9).
#include <echo/persistence/scene_rows.hpp>

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/shape_list_entry.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "edit_journal.hpp"
#include "journal_entry.hpp"
#include "scene_node_codec.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetSceneNode = "SetSceneNode";

class SetSceneNodeCommand final : public model::Command {
public:
    SetSceneNodeCommand(ActorId actor, std::optional<model::SceneNode> next,
                        std::optional<model::SceneNode> previous, std::string label)
        : actor_(actor), next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}

    void        apply(model::DocumentEditor& editor) override { editor.set_actor_scene_node(actor_, next_); }
    void        revert(model::DocumentEditor& editor) override { editor.set_actor_scene_node(actor_, previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + label_.size();
        for (const auto* node : {&next_, &previous_}) {
            if (!node->has_value()) continue;
            for (const model::SceneShape& s : (*node)->shapes) {
                bytes += sizeof s + s.geometry.size() + s.shape_list_entry.size();
            }
        }
        return bytes;
    }

private:
    ActorId                         actor_{};
    std::optional<model::SceneNode> next_;
    std::optional<model::SceneNode> previous_;
    std::string                     label_;
};

bool row_offsets_fit(const model::ScenePropRow& row) noexcept {
    const std::size_t size = row.bytes.size();
    if (size < sizeof(u64) || row.owner_offset > size - sizeof(u64)) return false;
    return !row.pose_offset.has_value() || row.pose_offset.value() < size;
}

void write_trs(ByteWriter& w, const Trs& t) {
    for (f32 v : {t.rot.x, t.rot.y, t.rot.z, t.rot.w, t.pos.x, t.pos.y, t.pos.z, t.scale.x, t.scale.y, t.scale.z}) {
        w.f32v(v);
    }
}

Trs read_trs(ByteReader& r) {
    Trs t;
    for (f32* v : {&t.rot.x, &t.rot.y, &t.rot.z, &t.rot.w, &t.pos.x, &t.pos.y, &t.pos.z, &t.scale.x, &t.scale.y,
                   &t.scale.z}) {
        *v = r.f32v();
    }
    return t;
}

AuthoredCommand make_set_scene_node(ActorId actor, ActorNameHash nodeid, std::optional<model::SceneNode> next,
                                    std::optional<model::SceneNode> previous, std::string label) {
    ByteWriter w;
    w.u32v(static_cast<u32>(actor));
    w.u64v(static_cast<u64>(nodeid));
    write_scene_node(w, next);
    write_scene_node(w, previous);
    w.str(label);
    if (has_shape_order(next) || has_shape_order(previous)) {
        w.u32v(kShapeOrderMark);
        write_shape_order(w, next);
        write_shape_order(w, previous);
    }
    if (has_shape_claim(next) || has_shape_claim(previous)) {
        w.u32v(kShapeClaimMark);
        write_shape_claim(w, next);
        write_shape_claim(w, previous);
    }

    AuthoredCommand out;
    out.entry.kind = std::string(kSetSceneNode);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetSceneNodeCommand>(actor, std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_set_scene_node(ByteReader& r, const model::Document* doc, bool* unresolved) {
    const auto stored = static_cast<ActorId>(r.u32v());
    const auto nodeid = static_cast<ActorNameHash>(r.u64v());
    std::optional<model::SceneNode> next;
    std::optional<model::SceneNode> previous;
    if (!read_scene_node(r, next) || !read_scene_node(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    u32 mark = r.exhausted() ? 0 : r.u32v();
    if (mark == kShapeOrderMark) {
        if (!read_shape_order(r, next) || !read_shape_order(r, previous)) return {};
        mark = r.exhausted() ? 0 : r.u32v();
    }
    if (mark == kShapeClaimMark) {
        if (!read_shape_claim(r, next) || !read_shape_claim(r, previous)) return {};
        mark = r.exhausted() ? 0 : r.u32v();
    }
    if (mark != 0 || !r.ok()) return {};
    ActorId actor = stored;
    if (doc != nullptr) {
        const model::Actor* found = model::find_actor_by_nodeid(*doc, nodeid);
        if (found == nullptr) {
            if (unresolved != nullptr) *unresolved = true;
            return {};
        }
        actor = found->id;
    }
    return make_set_scene_node(actor, nodeid, std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_set_scene_node() {
    model::SceneNode node;
    node.names = 0xFFFFFFFFFFFFFFFFull;
    node.w0 = 7;
    node.w8 = 0x3F800000u;
    node.w52 = 2;
    node.has_w48 = true;
    node.w48_stock = 41;
    node.ref_pose.pos = Vec3{1.f, 2.f, 3.f};
    model::SceneShape shape;
    shape.key = 0x1122334455667788ull;
    shape.map1_key = 0x0102030405060708ull;
    shape.node_type = 10;
    shape.names = 0xFFFFFFFFFFFFFFFFull;
    shape.geometry = {1, 2, 3, 4, 5, 6, 7, 8};
    node.shapes.push_back(std::move(shape));
    model::SceneNode moved = node;
    moved.w48_stock.reset();
    return make_set_scene_node(ActorId{11}, static_cast<ActorNameHash>(0xA1B2C3D4E5F60718ull), std::move(moved),
                               std::move(node), "sample scene node");
}

constexpr journal::Entry kSceneNodeEntries[] = {
    {kSetSceneNode, &read_set_scene_node, &sample_set_scene_node},
};

Diagnostic diagnostic(Severity severity, const char* code, std::string message, std::string subject = {}) {
    return Diagnostic{severity, code, std::move(message), std::move(subject), {}};
}

const model::OpaqueBody* stored_scene(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::scene_emitter().type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return std::get_if<model::OpaqueBody>(&res.body);
    }
    return nullptr;
}

}  // namespace

void write_scene_rows(ByteWriter& w, const std::vector<model::ScenePropRow>& rows) {
    w.u32v(static_cast<u32>(rows.size()));
    for (const model::ScenePropRow& row : rows) {
        w.u32v(row.table);
        w.blob(row.bytes);
        w.u32v(row.owner_offset);
        w.boolv(row.pose_offset.has_value());
        w.u32v(row.pose_offset.value_or(0));
    }
}

bool read_scene_rows(ByteReader& r, std::vector<model::ScenePropRow>& rows) {
    constexpr std::size_t kMinRowBytes = 4 + 8 + 4 + 1 + 4;
    const u32 count = r.u32v();
    if (!r.plausible(count, kMinRowBytes)) return false;
    rows.assign(count, {});
    for (model::ScenePropRow& row : rows) {
        row.table = r.u32v();
        row.bytes = r.blob();
        row.owner_offset = r.u32v();
        const bool has_pose = r.boolv();
        const u32  pose = r.u32v();
        if (has_pose) row.pose_offset = pose;
        if (!r.ok() || !row_offsets_fit(row)) return false;
    }
    return true;
}

namespace {
// A word stored as 8 bytes, refused rather than truncated when the field is narrower than its value.
template <typename Word>
bool read_wide_word(ByteReader& r, Word& out) {
    const u64 value = r.u64v();
    if (!r.ok() || value > static_cast<u64>(std::numeric_limits<Word>::max())) return false;
    out = static_cast<Word>(value);
    return true;
}
}  // namespace

void write_scene_node(ByteWriter& w, const std::optional<model::SceneNode>& node) {
    w.boolv(node.has_value());
    if (!node) return;
    w.u64v(node->names);
    // +816 w0/w8 are 64-bit on 836 stock rows (SG-REBUILD); the format holds 8 bytes whatever the field width.
    w.u64v(static_cast<u64>(node->w0));
    w.u64v(static_cast<u64>(node->w8));
    w.u32v(node->w52);
    w.boolv(node->has_w48);
    w.boolv(node->w48_stock.has_value());
    w.u32v(node->w48_stock.value_or(0));
    write_trs(w, node->ref_pose);
    w.u32v(static_cast<u32>(node->shapes.size()));
    for (const model::SceneShape& s : node->shapes) {
        w.u64v(s.key);
        w.u64v(s.map1_key);
        w.u32v(s.node_type);
        w.u64v(s.names);
        w.blob(s.geometry);
        w.blob(s.shape_list_entry);
    }
}

bool read_scene_node(ByteReader& r, std::optional<model::SceneNode>& out) {
    out.reset();
    if (!r.boolv()) return r.ok();
    model::SceneNode node;
    node.names = r.u64v();
    if (!read_wide_word(r, node.w0) || !read_wide_word(r, node.w8)) return false;
    node.w52 = r.u32v();
    node.has_w48 = r.boolv();
    const bool has_stock = r.boolv();
    const u32  stock = r.u32v();
    if (has_stock) node.w48_stock = stock;
    node.ref_pose = read_trs(r);
    constexpr std::size_t kMinShapeBytes = 8 + 8 + 4 + 8 + 4 + 4;
    const u32 count = r.u32v();
    if (!r.plausible(count, kMinShapeBytes)) return false;
    node.shapes.resize(count);
    for (model::SceneShape& s : node.shapes) {
        s.key = r.u64v();
        s.map1_key = r.u64v();
        s.node_type = r.u32v();
        s.names = r.u64v();
        s.geometry = r.blob();
        s.shape_list_entry = r.blob();
        if (!r.ok()) return false;
        if (!s.shape_list_entry.empty() && !codecs::decode_shape_list_entry(s.shape_list_entry).has_value()) return false;
    }
    if (!r.ok()) return false;
    out = std::move(node);
    return true;
}

bool has_shape_order(const std::optional<model::SceneNode>& node) {
    return node && std::any_of(node->shapes.begin(), node->shapes.end(), [](const model::SceneShape& s) { return s.map1_position.has_value(); });
}

void write_shape_order(ByteWriter& w, const std::optional<model::SceneNode>& node) {
    const std::size_t count = node ? node->shapes.size() : 0;
    w.u32v(static_cast<u32>(count));
    for (std::size_t i = 0; i < count; ++i) {
        w.boolv(node->shapes[i].map1_position.has_value());
        w.u32v(node->shapes[i].map1_position.value_or(0));
    }
}

bool read_shape_order(ByteReader& r, std::optional<model::SceneNode>& node) {
    const u32 count = r.u32v();
    if (!r.ok() || count != (node ? node->shapes.size() : 0)) return false;
    for (u32 i = 0; i < count; ++i) {
        const bool has = r.boolv();
        const u32 position = r.u32v();
        if (has) node->shapes[i].map1_position = position;
    }
    return r.ok();
}

bool has_shape_claim(const std::optional<model::SceneNode>& node) { return node && node->owned_shapes != 0; }

void write_shape_claim(ByteWriter& w, const std::optional<model::SceneNode>& node) {
    w.boolv(node.has_value());
    w.u32v(node ? node->owned_shapes : 0);
}

bool read_shape_claim(ByteReader& r, std::optional<model::SceneNode>& node) {
    const bool present = r.boolv();
    const u32 owned = r.u32v();
    if (!r.ok() || present != node.has_value()) return false;
    if (node) node->owned_shapes = owned;
    return true;
}

Result<AuthoredCommand> author_set_scene_node(ActorId actor, ActorNameHash nodeid, std::optional<model::SceneNode> next,
                                              std::optional<model::SceneNode> previous, std::string label) {
    for (const auto* node : {&next, &previous}) {
        if (!node->has_value()) continue;
        for (const model::SceneShape& s : (*node)->shapes) {
            if (s.shape_list_entry.empty() || codecs::decode_shape_list_entry(s.shape_list_entry).has_value()) continue;
            return Result<AuthoredCommand>(std::vector<Diagnostic>{diagnostic(Severity::Blocking, "SCN.NODE.BAD_SHAPE_ENTRY",
                "a shape's +872 entry bytes do not decode (codecs/shape_list_entry.hpp), so SHP-872 could not emit it.",
                label)});
        }
    }
    return Result<AuthoredCommand>(make_set_scene_node(actor, nodeid, std::move(next), std::move(previous),
                                                       std::move(label)));
}

Result<std::unordered_set<u64>> stored_shape_parents(const model::Document& doc) {
    std::unordered_set<u64> owners;
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) return Result<std::unordered_set<u64>>(std::move(owners));
    Result<codecs::ScenePlacementModel> placement = codecs::scene_model_from_body(*body);
    if (!placement.has_value()) {
        return Result<std::unordered_set<u64>>(
            std::vector<Diagnostic>(placement.diagnostics().begin(), placement.diagnostics().end()));
    }
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(placement.value().remainder);
    if (!scene.has_value()) {
        return Result<std::unordered_set<u64>>(
            std::vector<Diagnostic>(scene.diagnostics().begin(), scene.diagnostics().end()));
    }
    // A node's id is its key's position in slot_by_name (plan §4.2a); table_u32_b holds its type.
    const codecs::SceneNodeGraph& graph = scene.value().node_graph;
    const auto& keys = graph.slot_by_name.rows;
    const std::size_t nodes = std::min({keys.size(), graph.table_u32_b.size(), graph.vertex_of_node.size()});
    for (std::size_t node = 0; node < nodes; ++node) {
        const u32 type = graph.table_u32_b[node];
        if (type < 6 || type > 10) continue;
        const u32 vertex = graph.vertex_of_node[node];
        if (vertex >= graph.vertices.size()) continue;
        const u32 edge = graph.vertices[vertex].parent_edge;
        if (edge >= graph.edges.size()) continue;
        const u32 parent = graph.edges[edge].from_node;
        if (parent < keys.size()) owners.insert(keys[parent].key);
    }
    return Result<std::unordered_set<u64>>(std::move(owners));
}

Result<std::size_t> fill_scene_nodes(model::Document& doc,
                                     std::vector<std::pair<u64, model::SceneNode>> nodes) {
    std::unordered_map<u64, model::Actor*> by_nodeid;
    by_nodeid.reserve(doc.actors.size());
    for (model::Actor& a : doc.actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);

    model::CommandStack stack(doc);
    std::size_t given = 0;
    for (auto& [nodeid, node] : nodes) {
        const auto it = by_nodeid.find(nodeid);
        if (it == by_nodeid.end() || it->second->scene_node.has_value()) continue;
        stack.editor().set_actor_scene_node(it->second->id, std::move(node));
        ++given;
    }
    Result<std::size_t> out(given);
    for (const Diagnostic& d : stack.diagnostics()) out.add(d);
    return out;
}

std::unordered_map<u64, u32> slots_before_journal(const model::Document& doc, std::span<const JournaledCommand> journal) {
    std::unordered_map<u64, u32> slots;
    const std::optional<std::vector<ActorSetEvent>> events = actor_set_events(journal);
    if (!events) return slots;
    for (const model::Actor& a : doc.actors) {
        if (const std::optional<u32> slot = codecs::declared_actor_slot(a)) slots.emplace(static_cast<u64>(a.nodeid), *slot);
    }
    std::vector<u32> moved;
    for (auto event = events->rbegin(); event != events->rend(); ++event) {
        moved.clear();
        for (const auto& [nodeid, slot] : event->actors) {
            if (slot) moved.push_back(*slot);
        }
        std::sort(moved.begin(), moved.end());
        if (event->insert) {
            for (const auto& [nodeid, slot] : event->actors) slots.erase(nodeid);
            for (auto& [nodeid, slot] : slots) {
                slot -= static_cast<u32>(std::lower_bound(moved.begin(), moved.end(), slot) - moved.begin());
            }
        } else {
            for (auto& [nodeid, slot] : slots) {
                for (u32 entering : moved) {
                    if (entering <= slot) ++slot;
                }
            }
            for (const auto& [nodeid, slot] : event->actors) {
                if (slot) slots[nodeid] = *slot;
            }
        }
    }
    return slots;
}

Result<std::size_t> migrate_scene_nodes(model::Document& doc, std::span<const JournaledCommand> journal) {
    const std::unordered_map<u64, u32> import_slots = slots_before_journal(doc, journal);
    Result<codecs::SceneSourceImport> sources = codecs::import_scene_sources(doc, import_slots.empty() ? nullptr : &import_slots);
    if (!sources.has_value()) {
        return Result<std::size_t>(std::vector<Diagnostic>(sources.diagnostics().begin(), sources.diagnostics().end()));
    }
    // Import's per-actor warnings (subject_id = the actor's nodeid, set by scene_emit's actor_warning) matter only for
    // the actors this fill gives a node or leaves without one; an actor that already holds its node from the saved
    // section lost nothing. One without an id cannot be matched, so it is kept, never dropped.
    std::unordered_set<u64> nodeless;
    for (const model::Actor& a : doc.actors) {
        if (!a.scene_node) nodeless.insert(static_cast<u64>(a.nodeid));
    }
    Result<std::size_t> out = fill_scene_nodes(doc, std::move(sources.value().scene_nodes));
    for (const Diagnostic& d : sources.diagnostics()) {
        const bool about_actor = d.code == "SCN.IMPORT.ROW_816" || d.code == "SCN.IMPORT.FRESH_NODE";
        assert((!about_actor || d.subject_id != 0) && "a per-actor import warning is built by actor_warning, with its id");
        if (!about_actor || d.subject_id == 0 || nodeless.contains(d.subject_id)) out.add(d);
    }
    return out;
}

namespace journal {
std::span<const Entry> scene_node_journal_entries() noexcept { return kSceneNodeEntries; }
}  // namespace journal

}  // namespace echo::persist
