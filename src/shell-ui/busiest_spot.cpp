#include <ui/busiest_spot.hpp>

#include <algorithm>

#include <echo/codecs/visibility_resource.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/app_jobs.hpp>
#include <ui/controller.hpp>
#include <ui/map_copy.hpp>

namespace echo::ui {

u64 busiest_spot_triangles(const VisPreviewPlan& plan, std::span<const ActorTriangles> objects) {
    std::vector<u64> gated(plan.gated_actors.size());
    u64              always = 0, all = 0;   // drawn from everywhere; everything there is
    for (const ActorTriangles& object : objects) {
        all += object.triangles;
        const auto at = std::ranges::lower_bound(plan.gated_actors, object.actor);
        if (at != plan.gated_actors.end() && *at == object.actor) gated[static_cast<std::size_t>(at - plan.gated_actors.begin())] += object.triangles;
        else always += object.triangles;
    }
    const codecs::VisibilityResource* pvs = plan.pvs();
    const u64                         cells = pvs != nullptr ? pvs->cell_count() : 0;
    if (cells == 0) return all;

    struct Row {
        u32 bit, slot;
    };
    std::vector<Row> rows;
    for (const VisPreviewRow& r : plan.rows) {
        if (r.actor_slot == kVisPreviewNoActor || gated[r.actor_slot] == 0) continue;
        const codecs::VisibilityCategory& category = pvs->categories[r.category];
        const u32                         bit = category.offset + r.index;
        if (r.index < category.count && bit / 32 < pvs->string_words) rows.push_back({bit, r.actor_slot});
    }
    // The bits are read here because visibility_bit counts the cells on every call.
    std::vector<u64> counted_in(gated.size(), cells);   // an object can own several rows
    u64              most = 0;
    for (u64 cell = 0; cell < cells; ++cell) {
        if (cell < plan.reachable.size() && !plan.reachable[cell]) continue;
        const u32* seen = pvs->bits.data() + cell * pvs->string_words;
        u64        here = always;
        for (const Row& row : rows) {
            if ((seen[row.bit / 32] >> (row.bit % 32) & 1) == 0 || counted_in[row.slot] == cell) continue;
            counted_in[row.slot] = cell;
            here += gated[row.slot];
        }
        most = std::max(most, here);
    }
    return most;
}

std::optional<u64> BusiestSpot::triangles(const EditorController& c, const std::shared_ptr<const MapCost>& cost, std::chrono::steady_clock::time_point now) {
    const Stamp stamp{vis_preview_stamp(c), c.document_generation(), c.session().graphs() ? c.session().graphs()->revision() : 0, cost->revision};
    if (document_ != stamp.document) work_.clear();
    document_ = stamp.document;
    const std::shared_ptr<const u64>& measured = work_.tick(stamp, now, [&] {
        static MapCopy copy(MapCopy::After::Dropped);
        std::function<VisPreviewPlan()> plan = vis_preview_job(c, 0, copy);
        if (!plan) return std::future<std::shared_ptr<const u64>>();
        return app_async([cost, plan = std::move(plan)] { return std::make_shared<const u64>(busiest_spot_triangles(plan(), cost->object_triangles)); });
    });
    return measured ? std::optional(*measured) : std::nullopt;
}

}  // namespace echo::ui
