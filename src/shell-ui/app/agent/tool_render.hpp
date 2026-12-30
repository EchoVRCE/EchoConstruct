#pragma once
// ec_render (MCP_DESIGN 6.5, 16.1): a capture queue that never blocks a thread it does not own. Workers submit and
// return a future; the main thread's pump submits one capture ticket at a time and polls it without waiting; a
// dedicated encoder thread turns the collected frame into PNG.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <echo/mcp/ec_tools.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/material_ball.hpp>

#include "agent/json_util.hpp"
#include "agent/scene_index.hpp"

namespace echo::agent {

// The three PreviewRenderer capture methods, behind an interface a test can fake without a GPU.
class CaptureDevice {
public:
    virtual ~CaptureDevice() = default;
    virtual bool shading_ready() const = 0;
    virtual Result<render::CaptureTicket> submit_capture(const render::FlyCamera&, u32 w, u32 h, const render::CaptureOptions&) = 0;
    virtual std::optional<Result<render::CapturedFrame>> try_collect(render::CaptureTicket) = 0;
};

inline bool g_mutant_not_resident_fails = false;   // must-fail: a capture refused while lighting stages fails the render

class PreviewCaptureDevice final : public CaptureDevice {
public:
    explicit PreviewCaptureDevice(render::PreviewRenderer& r) : r_(r) {}
    bool shading_ready() const override { return r_.shading_ready(); }
    Result<render::CaptureTicket> submit_capture(const render::FlyCamera& c, u32 w, u32 h, const render::CaptureOptions& o) override {
        return r_.submit_capture(c, w, h, o);
    }
    std::optional<Result<render::CapturedFrame>> try_collect(render::CaptureTicket t) override { return r_.try_collect(t); }
private:
    render::PreviewRenderer& r_;
};

// A fitted view: the camera, its size, and what the response says about it.
struct RenderView {
    render::FlyCamera camera;
    u32               width{768}, height{768};
    std::string       projection;
    Json              grid;     // top_down: {origin, step_m}
    Json              legend;   // [[n, handle, name, px, py], ...]
    std::vector<ActorId> highlight;   // outlined in the frame
};
// user_camera: the user's viewport camera, for view "user" (main thread only).
Result<RenderView> fit_view(const SceneSnapshot&, const Json& args, const render::FlyCamera* user_camera = nullptr);
inline bool g_mutant_render_no_highlight = false;   // must-fail: the capture ignores highlight
inline bool g_mutant_render_no_wait = false;        // must-fail: the default wait_ms is 0
inline bool g_mutant_render_batch_first_only = false;   // must-fail: a views batch queues only its first view
inline bool g_mutant_render_ball_plain = false;         // must-fail: a material ball renders without the ball's options
inline bool g_mutant_render_busy_fails = false;         // must-fail: a capture refused while another is in flight fails

// material.preview: a material ball's camera and capture options, made on the main thread (MATERIALS_DESIGN 5.5).
struct BallView {
    render::FlyCamera      camera;
    render::CaptureOptions options;
    bool                   approximate{};
    std::string            why;
};
inline constexpr u32 kBallRenderPx = 256;
// Pixel position of a world point in a fitted view, or nullopt behind the camera.
std::optional<std::pair<f32, f32>> project_to_pixel(const RenderView&, Vec3 p);

class RenderService final : public mcp::CaptureQueue {
public:
    using SnapshotFn = std::function<std::shared_ptr<const SceneSnapshot>()>;
    using UserCameraFn = std::function<std::optional<render::FlyCamera>()>;   // called on the main thread (pump)
    // key: the material's mat:<hex>; target: an actor to light (Moving) or frame (Still) it at. Main thread (pump).
    using BallShotFn = std::function<Result<BallView>(u64 key, bool still, std::optional<ActorId> target)>;
    static constexpr int kDefaultWaitMs = 10000;
    static constexpr u32 kPerMinute = 10;
    static constexpr u32 kKeptResults = 8;
    static constexpr u32 kQueuedPerSession = 4;   // renders a session may have unfinished; they run in order

    RenderService(CaptureDevice& device, SnapshotFn snapshot, UserCameraFn user_camera = {}, BallShotFn ball_shot = {});
    ~RenderService() override;
    RenderService(const RenderService&) = delete;
    RenderService& operator=(const RenderService&) = delete;

    std::future<mcp::ToolResult> submit(std::string_view args_json, const mcp::CallContext& ctx) override;   // any worker
    void pump();   // main thread, once per frame; one atomic load when there is nothing to do
    // render/<n>.png under the ec: scheme, for the resource provider.
    std::optional<mcp::ContentBlock> resource(std::string_view uri) const;

private:
    enum class State : u8 { Queued, Rendering, Encoding, Done };
    struct BallAsk {
        u64                    key{};
        bool                   still{};
        std::optional<ActorId> target;
        ui::BallShape          shape{};   // the moving ball's only
        ui::BallLight          light{};
    };
    struct Job {
        u32                                   id{};
        std::string                           session;
        RenderView                            view;
        bool                                  user_view{};   // view fitted in pump, from the user's camera then
        std::shared_ptr<const SceneSnapshot>  snap;          // with user_view
        Json                                  args;          // with user_view
        std::shared_ptr<const Job>            before;        // "after": the render this one is compared with
        std::vector<u8>                       rgba;          // the finished frame, kept for a later "after"
        bool                                  inline_image{};
        std::optional<BallAsk>                ball;          // a material ball in place of a fitted view
        bool                                  ball_approximate{};
        std::string                           ball_why;
        std::chrono::steady_clock::time_point deadline;
        std::promise<mcp::ToolResult>         promise;
        bool                                  answered{};
        State                                 state{State::Queued};
        render::CaptureTicket                 ticket{};
        render::CapturedFrame                 frame;
        std::vector<u8>                       png;
        std::optional<mcp::ToolResult>        final_result;
    };
    using JobPtr = std::shared_ptr<Job>;

    void answer(Job&, mcp::ToolResult);              // mutex held
    void finish(const JobPtr&, mcp::ToolResult);     // mutex held
    mcp::ToolResult pending_result(const Job&) const;
    mcp::ToolResult submit_batch(const Json& views, const Json& outer, const mcp::CallContext&);
    mcp::ToolResult collect_batch(const Json& ids);
    void encode_loop();
    void refresh_work_flag();                        // mutex held

    CaptureDevice&                   device_;
    SnapshotFn                       snapshot_;
    UserCameraFn                     user_camera_;
    BallShotFn                       ball_shot_;
    mutable std::mutex               mutex_;
    std::atomic<bool>                has_work_{false};
    std::deque<JobPtr>               queue_;
    JobPtr                           active_;
    std::map<u32, JobPtr>            jobs_;          // every live or kept job by id
    std::deque<u32>                  done_order_;
    std::map<std::string, std::deque<std::chrono::steady_clock::time_point>> recent_;   // per session, the last minute
    u32                              next_id_{1};
    std::deque<JobPtr>               encode_queue_;
    std::condition_variable          encode_cv_;
    bool                             stopping_{};
    std::thread                      encoder_;
};

}  // namespace echo::agent
