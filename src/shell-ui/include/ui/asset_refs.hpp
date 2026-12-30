#pragma once
// W7-SHARE: who uses an asset. Built once per edit (document generation and published changes) on the first read
// after it, then every "Used by N" and Go-to is a lookup.
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <ui/controller.hpp>

namespace echo::ui {

struct AssetRefs {
    std::unordered_map<u64, std::vector<ActorId>> material_users;   // material -> the objects with a slot drawing it, scene order
    std::unordered_map<u64, std::vector<ActorId>> model_users;      // model (mesh name) -> the objects placing it, scene order
};

// One actor's part of the table: every material its slots draw and the model it places (0: none).
struct ActorAssets {
    ActorId          actor{};
    std::vector<u64> slot_materials;
    u64              model{};
};
AssetRefs build_asset_refs(std::span<const ActorAssets>);

const AssetRefs&         asset_refs(EditorController&);
std::span<const ActorId> material_users(EditorController&, u64 material);
// The objects placing any part of the imported model `import_name`, each once.
std::vector<ActorId> import_users(EditorController&, std::string_view import_name);

inline bool g_mutant_refs_miss_material_slot = false;   // --mutant refs-miss-material-slot: only an object's first slot is read

}  // namespace echo::ui
