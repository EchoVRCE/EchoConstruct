#include <ui/collision_caches.hpp>

#include <echo/codecs/collision_model.hpp>
#include <echo/foundation/work_counters.hpp>
#include <ui/collision_overlay.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace echo::ui {
namespace {

// Everything removed_backdrop_triangles reads: the corpus files of `level`, the Document's deleted pieces, material
// swaps and backdrop source (through CorpusEnvironmentProvider), and whether the stock world is removed.
struct RemovedBackdropKey {
    std::filesystem::path                         corpus;
    std::string                                   level;
    decltype(model::Document::deleted_backdrop)   deleted;
    decltype(model::Document::backdrop_materials) materials;
    decltype(model::Document::backdrop_source)    source;
    bool                                          world_removed{};
};

bool same_removal(const RemovedBackdropKey& a, const RemovedBackdropKey& b) {
    return a.corpus == b.corpus && a.level == b.level && a.materials == b.materials && a.source == b.source
        && a.world_removed == b.world_removed && (a.deleted == b.deleted || perf::mutant("of6-backdrop-key-no-deleted"));
}

std::shared_ptr<const std::vector<codecs::Triangle>> removed_backdrop_cached(const EditorController::ShippedCollisionInput& input) {
    static std::mutex lock;
    static std::array<std::pair<RemovedBackdropKey, std::shared_ptr<const std::vector<codecs::Triangle>>>, 2> recent;   // [0] newest
    const model::Document& doc = *input.document;
    RemovedBackdropKey key{input.corpus, input.level, doc.deleted_backdrop, doc.backdrop_materials, doc.backdrop_source,
                           codecs::stock_world_removed(doc)};
    {
        std::lock_guard hold(lock);
        for (const auto& [held, triangles] : recent) {
            if (triangles != nullptr && same_removal(held, key)) return triangles;
        }
    }
    auto triangles = std::make_shared<const std::vector<codecs::Triangle>>(removed_backdrop_triangles(input.corpus, input.level, doc));
    std::lock_guard hold(lock);
    recent[1] = std::move(recent[0]);
    recent[0] = {std::move(key), triangles};
    return triangles;
}

}  // namespace

ShippedCollision read_shipped_collision_cached(const EditorController::ShippedCollisionInput& input) {
    CollisionCaches caches;
    caches.stock = &collision_stock_cache();
    caches.bake = &collision_bake_memo();
    caches.stack = input.stack;
    caches.generations = input.generations;
    caches.physics_only = true;
    caches.bake_threads = std::clamp(std::thread::hardware_concurrency(), 2u, 9u) - 1;   // cores - 1, in 1..8
    const std::shared_ptr<const std::vector<codecs::Triangle>> removed = removed_backdrop_cached(input);
    return shipped_collision(*input.document, *removed, caches);
}

}  // namespace echo::ui
