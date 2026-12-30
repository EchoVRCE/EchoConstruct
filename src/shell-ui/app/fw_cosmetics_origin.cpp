#include <ui/cosmetic_display.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/origin_rebuild.hpp>

#include <string>
#include <vector>

#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/feature_origins.hpp>

// FW-COSMETICS's origin recogniser and its "remove copy" remover (FWR-36; design 2.7 rule 3, K3). By
// ui/origin_rebuild.hpp's link rule this file includes module headers only and is compiled into the editor and into
// fw_origin_tests.
namespace echo::ui::origin_cosmetics {
namespace {

// By kind, not by key (ORIGIN-MODEL-CORRECTION.md 3): every copied reward row the map holds, whatever map name its key
// carries. No pre-FW route adds an Opaque resource whose one field is a reward row: the pre-FW Opaque writers store CR
// table states under the type's own name with the emitter's layout [read: level_table_patches.cpp:882], never a
// kNoSpec body named by a map-scoped key. Should another writer ever make one, this over-matches, which fails closed.
std::vector<model::FeatureOrigin> recognise_copies(const ui::OriginRecognizeContext& ctx) {
    std::vector<model::FeatureOrigin> rows;
    if (perf::mutant("cosmetics-recognizer-misses")) return rows;
    for (const ui::RewardCopy& copy : ui::reward_copies(ctx.doc)) {
        model::FeatureOrigin r;
        r.subject = model::FeatureOrigin::Subject::Resource;
        r.key     = copy.key;
        r.gate    = std::string(ctx.gate);
        r.carry   = ui::evidence::carries(r.gate);
        rows.push_back(std::move(r));
    }
    return rows;
}

const bool kRegistered = [] {
    (void)ui::OriginRecognizerRegistration{feature_keys::kCosmeticsCopy, recognise_copies};
    (void)persist::ResourceRemoverRegistration{feature_keys::kCosmeticsCopy, ui::author_remove_reward_copy};
    return true;
}();

}  // namespace
}  // namespace echo::ui::origin_cosmetics
