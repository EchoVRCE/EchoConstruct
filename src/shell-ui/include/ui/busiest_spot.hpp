#pragma once
// The most triangles of still objects drawn from any one place in the map, by the visibility the export ships: what the
// Quest export's own report calls the busiest spot, before it combines and simplifies. Models count at full detail.
#include <optional>

#include <ui/map_cost.hpp>
#include <ui/vis_preview.hpp>

namespace echo::ui {

u64 busiest_spot_triangles(const VisPreviewPlan&, std::span<const ActorTriangles>);

// Measured on a worker once edits pause; ask every frame while the number is shown.
class BusiestSpot {
public:
    // The last number, also while a newer one is being measured; nullopt until the first.
    std::optional<u64> triangles(const EditorController&, const std::shared_ptr<const MapCost>&, std::chrono::steady_clock::time_point now);

private:
    struct Stamp {
        VisPreviewStamp edit;
        u64             document{}, graphs{}, cost{};
        bool operator==(const Stamp&) const = default;
    };
    SettledWork<Stamp, u64> work_;
    u64                     document_{};
};

}  // namespace echo::ui
