#include <ui/asset_refs.hpp>

#include <algorithm>
#include <unordered_set>

#include <echo/importers/model_import.hpp>

namespace echo::ui {
namespace {

struct Cached {
    u64       generation{~0ull};
    u64       publishes{~0ull};
    AssetRefs refs;
};

std::vector<ActorAssets> actor_assets(const EditorController& c) {
    const auto&          actors = c.document().actors;
    std::vector<ActorId> ids;
    ids.reserve(actors.size());
    for (const model::Actor& actor : actors) ids.push_back(actor.id);
    const auto slots = c.prop_material_slots(ids);

    std::vector<ActorAssets> rows(actors.size());
    for (std::size_t i = 0; i < actors.size(); ++i) {
        rows[i].actor = actors[i].id;
        rows[i].model = importers::static_model_of(actors[i]).value_or(0);
        if (slots.size() != actors.size()) continue;
        for (const EditorController::PropMaterialSlot& slot : slots[i]) rows[i].slot_materials.push_back(slot.material);
    }
    return rows;
}

}  // namespace

AssetRefs build_asset_refs(std::span<const ActorAssets> actors) {
    AssetRefs refs;
    for (const ActorAssets& a : actors) {
        if (a.model != 0) refs.model_users[a.model].push_back(a.actor);
        const std::size_t read = g_mutant_refs_miss_material_slot ? std::min<std::size_t>(a.slot_materials.size(), 1) : a.slot_materials.size();
        for (std::size_t i = 0; i < read; ++i) {
            const u64 material = a.slot_materials[i];
            if (material == 0) continue;
            std::vector<ActorId>& users = refs.material_users[material];
            if (users.empty() || users.back() != a.actor) users.push_back(a.actor);   // two slots of one object: listed once
        }
    }
    return refs;
}

const AssetRefs& asset_refs(EditorController& c) {
    static std::unordered_map<const EditorController*, Cached> cache;
    Cached& k = cache[&c];
    if (k.generation == c.document_generation() && k.publishes == c.counters().publishes) return k.refs;
    k.generation = c.document_generation();
    k.publishes = c.counters().publishes;
    k.refs = build_asset_refs(actor_assets(c));
    return k.refs;
}

std::span<const ActorId> material_users(EditorController& c, u64 material) {
    const AssetRefs& refs = asset_refs(c);
    const auto       found = refs.material_users.find(material);
    return found == refs.material_users.end() ? std::span<const ActorId>{} : std::span<const ActorId>(found->second);
}

std::vector<ActorId> import_users(EditorController& c, std::string_view import_name) {
    std::vector<ActorId> users;
    const AssetRefs&     refs = asset_refs(c);
    for (const ImportSource& source : c.import_sources()) {
        if (source.name != import_name) continue;
        std::unordered_set<u32> seen;
        for (u64 mesh : source.meshes) {
            const auto found = refs.model_users.find(mesh);
            if (found == refs.model_users.end()) continue;
            for (ActorId actor : found->second) {
                if (seen.insert(static_cast<u32>(actor)).second) users.push_back(actor);
            }
        }
    }
    return users;
}

}  // namespace echo::ui
