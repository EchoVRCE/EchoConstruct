#pragma once
#include <chrono>
#include <memory>
#include <optional>

#include <ui/controller.hpp>

namespace echo::ui {

// A worker's own copy of the open map, taken a few milliseconds a call: a whole one is a visible hitch.
class MapCopy {
public:
    static constexpr std::chrono::milliseconds kStep{2};

    // Kept: the last copy stays in memory, and the next one takes over what is still the same once nobody else holds it.
    enum class After : u8 { Kept, Dropped };

    explicit MapCopy(After after);
    ~MapCopy();

    // Null until the copy is whole. Another `change`, or another map, starts over; pass a number that moves with
    // whatever the reader looks at.
    std::shared_ptr<const model::Document> next(const EditorController&, u64 change);
    // The same with what the shipped collision needs beside the map.
    std::optional<EditorController::ShippedCollisionInput> next_input(const EditorController&, u64 change);

    // The map was closed: no copy keeps its last one.
    static void forget_all();

    struct Refresh;   // EditorController::shipped_collision_input runs one too, in a single step

private:
    After                             after_;
    u64                                document_{}, change_{};
    EditorController::DocumentSnapshot last_;
    std::unique_ptr<Refresh>           running_;
};

}  // namespace echo::ui
