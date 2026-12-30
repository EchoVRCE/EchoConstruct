#pragma once
// Moves, turns and sizes the whole selection, objects and lights together: shown live, then one undo step.
// The viewport's drag and the boxes under Position and size both use it.

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <ui/controller.hpp>

namespace echo::ui {

// What the selected things have in common, for the boxes under Position and size. Empty: they differ.
struct SharedPose {
    using Axes = std::array<std::optional<double>, 3>;
    Axes position, rotation /* degrees */, scale;
    bool has_scale{};   // lights have none, so any light in the selection turns it off
};
SharedPose shared_pose(EditorController&, std::span<const ActorId>, std::span<const LightId>);
SharedPose shared_pose(std::span<const Trs>, bool has_scale);

class MoveEdit {
public:
    explicit MoveEdit(EditorController& controller) : controller_(controller) {}

    // Starts from the selection as it is now. False when nothing in it can move. An object whose parent is selected
    // too, and a light on a selected object, follow it instead of moving a second time.
    bool begin();
    bool begin(std::span<const ActorId>, std::span<const LightId>);
    bool active() const noexcept { return active_; }

    // Shows a change without an undo step. Both count from where things stood at begin(), not from the last call.
    void offset(Vec3 by);
    void change(const std::function<Trs(const Trs& start)>&);

    Status commit();   // one undo step, or none when nothing moved
    void   cancel();   // everything back to where it stood

private:
    struct MovedLight {
        LightId id;
        Trs     start, now;
    };
    EditorController&                    controller_;
    std::vector<std::pair<ActorId, Trs>> roots_;
    std::vector<MovedLight>              lights_;
    bool                                 active_{};
};

}  // namespace echo::ui
