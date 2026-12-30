#pragma once

// The editor's wait for its next frame, which runs queued agent items while it waits (OWNERFIX6 F3c). Defined in
// platform_win32.cpp; the frame-model test rig calls the same helper.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace echo::mcp {

struct FrameWaitOptions {
    bool run_items   = true;   // false: of6-no-idle-pump (wait on the frame alone, as before F3c)
    bool check_frame = true;   // false: of6-idle-pump-ignores-frame (run items whatever the frame)
};

struct FrameWait {
    bool        frame_ready = false;   // `frame` was signalled and consumed (as WaitForSingleObject consumes it)
    std::size_t items_run   = 0;       // run_one() calls that returned true
};

// Main thread. Waits until `frame` is signalled or `until` passes. Each time `work` is signalled it calls run_one()
// until that returns false, checking `frame` (0 ms wait) before every call, so no item starts once the frame is due,
// and none starts once `until` has passed. `frame` may be null: then only `until` ends the wait (bake pacing).
// `work` may be null: then it waits on the frame alone. Alertable, like the wait it replaces.
FrameWait wait_frame_running_items(void* frame, void* work, std::chrono::steady_clock::time_point until,
                                   const std::function<bool()>& run_one, FrameWaitOptions = {});

// +1 per return with frame_ready, or per deadline return when `frame` is null. Any thread.
std::uint64_t frames_begun() noexcept;

}  // namespace echo::mcp
