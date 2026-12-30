// Emit_shape_list, the ShapeSet -> +872 wiring over SHP-872's
// shape_list.hpp API. Wired by K3b (the gun shapes are its first user).
#include <echo/codecs/scene_emit.hpp>

#include <array>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/shape_list.hpp>

namespace echo::codecs {
namespace {

Result<std::vector<u8>> refuse(std::string code, std::string message, std::string subject = {}) {
    return Result<std::vector<u8>>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}}});
}

template <class U>
Result<std::vector<u8>> carry(const Result<U>& from) {
    return Result<std::vector<u8>>(std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end()));
}

std::string hex(u64 v) {
    char buf[19];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

const model::OpaqueBody* stored_scene_body(const model::Document& doc) {
    static const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash("CGSceneResourceWin10")));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return std::get_if<model::OpaqueBody>(&res.body);
    }
    return nullptr;
}

}  // namespace

// The stored list is emptied and refilled in +872 order, so the type table, the headers and every
// pointer come from SHP-872's encoder; an unchanged set encodes back to the stored bytes.
Result<std::vector<u8>> emit_shape_list(const model::Document& doc, const ShapeSet& set) {
    const model::OpaqueBody* body = stored_scene_body(doc);
    if (body == nullptr) return refuse("SCN.EMIT.NO_SCENE", "the level holds no CGSceneResourceWin10; re-import the level");
    Result<ScenePlacementModel> model = scene_model_from_body(*body);
    if (!model.has_value()) return carry(model);
    Result<SceneResource> scene = decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return carry(scene);
    Result<ShapeList> decoded = decode_shape_list(scene.value().block_872);
    if (!decoded.has_value()) return carry(decoded);
    ShapeList list = std::move(decoded.value());

    std::unordered_map<u64, ShapeListEntry> stored;
    std::vector<u64> stored_keys;
    stored_keys.reserve(list.shapes.size());
    for (const ShapeListEntry& e : list.shapes) {
        stored_keys.push_back(e.key);
        stored.emplace(e.key, e);
    }

    // +872 takes the SShapeLists arrays in CShapeRef kind order: 0, 1, 4, 2, 3, 5.
    std::array<std::vector<const ShapeRef*>, 6> by_array;
    for (const ShapeRef& s : set.shapes) {
        if (s.shapelists_array >= by_array.size()) return refuse("SCN.SHAPES.NODE_TYPE", "shape " + hex(s.key) + " names no SShapeLists array", hex(s.key));
        auto& slots = by_array[s.shapelists_array];
        if (s.index >= slots.size()) slots.resize(s.index + 1, nullptr);
        slots[s.index] = &s;
    }
    std::vector<ShapeListEntry> entries;
    entries.reserve(set.shapes.size());
    for (const std::size_t a : {0, 1, 4, 2, 3, 5}) {
        for (const ShapeRef* s : by_array[a]) {
            if (s == nullptr) return refuse("SCN.SHAPES.INDEX", "the shape set leaves a gap in SShapeLists array " + std::to_string(a));
            if (s->shape_list_entry) {
                if (s->shape_list_entry->key != s->key) {
                    return refuse("SCN.SHAPES.ENTRY_KEY", "shape " + hex(s->key) + " carries the +872 entry of " + hex(s->shape_list_entry->key), hex(s->key));
                }
                ShapeListEntry entry = *s->shape_list_entry;
                // A shape in a stored one's place (its owner re-added) keeps that shape's rank among this
                // level's equal name rows; the donor's ranks are another writer's.
                if (const auto it = stored.find(s->key); it != stored.end()) {
                    entry.key_tie = it->second.key_tie;
                    entry.names_tie = it->second.names_tie;
                }
                entries.push_back(std::move(entry));
            } else if (const auto it = stored.find(s->key); it != stored.end()) {
                entries.push_back(it->second);
            } else {
                return refuse("SCN.SHAPES.NO_ENCODER",
                    "shape " + hex(s->key) + " has no +872 entry and none can be derived from its geometry yet; re-add it from its kit",
                    hex(s->key));
            }
        }
    }
    remove_shapes(list, stored_keys);
    provide_stock_types(list, entries);
    std::vector<Diagnostic> refused = insert_shapes(list, 0, entries);
    if (!refused.empty()) return Result<std::vector<u8>>(std::move(refused));
    return encode_shape_list(list);
}

}  // namespace echo::codecs
