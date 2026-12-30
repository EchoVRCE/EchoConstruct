#pragma once
// The editor side of the agent server (MCP_DESIGN 5, 21.0). Dispatch workers read the published snapshot without
// touching the main thread; writes run on the main thread through A2's MainQueue, inside pump(). Idle cost per
// frame: a few atomic loads.

#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <echo/foundation/id_name.hpp>
#include <echo/mcp/frame_wait.hpp>
#include <echo/mcp/main_queue.hpp>
#include <ui/controller.hpp>

#include "approval.hpp"
#include "cost_model.hpp"
#include "row_source.hpp"
#include "scene_index.hpp"

namespace echo::agent {

// Every row, from scratch: O(actors); main thread. `live` gives world bounds (else a small box at each pivot).
std::shared_ptr<const SceneSnapshot> build_snapshot(const ui::EditorController&, DocVer, const render::LiveScene* live = nullptr);
// Handles name the open map's objects from here on. A Bridge does this itself; a menu that makes handles before its Bridge calls it first.
void scope_handles_to_map(const ui::EditorController&);

template <class T>
using MainResult = std::future<Result<T>>;

class EditRun;

struct ActivityLine {
    std::string text;
    bool        ok{};
};

// The 21.0 contract names the editor `Shell`; the agent code works on the controller so its tests need no window.
// True only while pump() runs the main-thread queue (the on_main bodies), on that thread. The agent's UserIntent mint
// requires it, so an intent is never made on a dispatch worker or outside a request's main-thread hop.
bool in_main_pump() noexcept;

// A frame-start pump after a frame wait that ran agent items keeps to the bookkeeping, so a frame carries at most
// one long item (OWNERFIX6 F3c).
enum class FramePump : std::uint8_t { Items, BookkeepingOnly };

class Bridge {
public:
    // `live` gives the first rows their real bounds; a Bridge that is never pumped keeps the ones it starts with.
    Bridge(ui::EditorController&, mcp::MainQueue&, const render::LiveScene* live = nullptr);
    Bridge(const Bridge&)            = delete;
    Bridge& operator=(const Bridge&) = delete;
    ~Bridge();

    // Runs `fn` on the main thread inside pump(), in one go: for reads and small calls. ec_edit uses call_edit.
    template <class T>
    MainResult<T> on_main(std::function<Result<T>(ui::EditorController&)> fn, double cost_ms,
                          mcp::MainCost tag = mcp::MainCost::Other);

    // OWNERFIX6 I4: the main-thread items per MainCost, and the time publishes spent in with_deltas, since the last
    // reset_main_costs().
    struct MainCosts {
        mcp::MainCostTable by_tag{};
        double             with_deltas_ms{};       // summed
        double             max_with_deltas_ms{};
        const mcp::MainCostStats& operator[](mcp::MainCost tag) const { return by_tag[static_cast<std::size_t>(tag)]; }
    };
    void      reset_main_costs();
    MainCosts main_costs() const;

    // ec_edit from a dispatch worker (MCP_DESIGN 8.7): queues the call, then waits for its answer. A call estimated
    // over 8 ms, or one still running when its first 8 ms are spent, continues in 4 ms slices, one per frame, under
    // the edit lock; it stays one History step. A cancel (the client's, or the progress bar's) rolls it back.
    mcp::ToolResult call_edit(const mcp::CallContext&, std::string args);
    struct EditProgress {
        std::string label;
        std::size_t done{}, total{};
    };
    std::optional<EditProgress> edit_progress() const;   // main thread; set while a sliced call holds the lock
    // One frame's share of a sliced call: what the cost model charged its ops, and its measured time.
    struct SliceCost {
        std::size_t ops{};
        double      estimate_ms{};
        double      ms{};
        double      stage_ms{};   // of ms: staging the slice's changes into the batch snapshot
        std::size_t heavy{};      // ops charged at least a whole slice (CostModel::kSliceMs)
        bool        undo{};       // the frame reverted ops (a rollback or a replay's unwind)
    };
    const std::vector<SliceCost>& last_edit_slices() const noexcept { return last_slices_; }   // main thread
    void                        cancel_edit();            // main thread: the progress bar's Cancel
    bool                        edit_running() const noexcept { return edit_ != nullptr; }
    bool                        edit_unwinding() const;   // main thread: a sliced call is rolling back
    CostModel&                  costs() noexcept { return costs_; }

    std::shared_ptr<const SceneSnapshot> snapshot() const;   // never null
    DocVer                               ver() const;
    std::string                          map_of(u64 gen) const;   // the open map's level name while gen is current, else empty
    // Adds map_changed to a reply when the open map is not the one this session's previous call saw.
    mcp::ToolResult                      note_map_change(const mcp::CallContext&, mcp::ToolResult) const;
    // Once per frame, main thread. BookkeepingOnly: all of pump() except running queued items.
    void pump(ui::EditorController&, std::chrono::microseconds budget, FramePump = FramePump::Items);
    // Main thread, between frames: runs the front queued item only if it is tagged FindOwned, inside the in-pump
    // marker, with no per-frame bookkeeping (deferred applies, publishes, edit stages, approvals). Returns whether
    // an item ran.
    bool pump_gap_item();
    // The frame wait's options, with the of6-no-idle-pump and of6-idle-pump-ignores-frame switches applied.
    static mcp::FrameWaitOptions frame_wait_options();
    // +1 per frame-start step that started, stepped, unwound or concluded an edit (rows only).
    std::uint64_t edit_stages() const noexcept { return edit_stages_; }
    void defer_background_apply(std::function<void()>);                   // runs after the open batch closes

    // The batch engine's side (main thread). While a batch is open, published changes neither bump ver nor
    // replace the snapshot, so a concurrent read sees the state before the batch or after it, never between.
    void begin_batch();
    void end_batch(bool changed);   // publishes once when `changed`; the next pump runs the deferred applies
    // end_batch(true) for a batch whose post-state was staged across its slices (OpContext::current() from
    // `before`): publishing it is a pointer swap. Falls back to a full publish when `before` is no longer the
    // published snapshot or a delta needs a rebuild. A resource the batch created (id >= `first_new_resource`)
    // is in no row the batch did not add, so its ResourceChanged needs none; nor does a resource that is not a model.
    void end_batch_staged(const SceneSnapshot& before, const SceneSnapshot& staged, ChangeEntry merged, u32 first_new_resource);
    bool batch_open() const noexcept { return batch_open_; }
    // The id names a read hands its worker (rule W, FW-HEXFIX 2.1). read_names_now builds them, on the main thread.
    // While a batch holds the main thread, a read names through batch_read_names (any thread): the names of the
    // state before the batch, the state that read sees, when a read already named that state. Otherwise there are
    // none, and the read waits for the main thread like any pool read (a sliced batch pumps between slices).
    foundation::IdNamerSources                read_names_now();
    std::optional<foundation::IdNamerSources> batch_read_names() const;
    bool on_main_thread() const noexcept { return std::this_thread::get_id() == main_thread_; }
    // Every SceneDelta since the last publish, the open batch's included; main thread (OpContext::current).
    const std::vector<model::SceneDelta>& pending_deltas() const noexcept { return shared_->pending; }
    void publish_now();             // after an undo, redo or commit whose reply reports the new ver
    // Document rows every publish so far has read: a frame's publish work as a count, which load cannot change.
    std::size_t publish_rows_read() const noexcept { return publish_rows_read_.load(std::memory_order_relaxed); }

    // The viewport's LiveScene, for world bounds and visual raycasts; main thread. Null leaves pivot boxes.
    void                     set_live_scene(const render::LiveScene* live) noexcept { live_ = live; }
    const render::LiveScene* live_scene() const noexcept { return live_; }
    // The user pressed a button that runs a batch: its undo step doesn't say "Agent", and its issues stay listed.
    void set_user_edit(bool on) noexcept { user_edit_ = on; }
    bool user_edit() const noexcept { return user_edit_; }

    mcp::MainQueue&       queue() noexcept { return queue_; }
    ApprovalQueue&        approvals() noexcept { return approvals_; }
    ui::EditorController& controller() noexcept { return controller_; }

    void                     log(std::string text, bool ok);
    std::deque<ActivityLine> activity() const;

    // ec_edit dry-run plans (id -> args and the ver they were planned at) and ec_history checkpoints. Main thread.
    std::map<std::string, std::pair<std::string, DocVer>> plans;
    std::map<std::string, std::size_t>                    checkpoints;

    // Must-fail switches for agent_batch_tests: publish every change at once, even inside a batch; run every
    // ec_edit call in one go, however long.
    static inline bool mutant_publish_inside_batch = false;
    static inline bool mutant_no_slicing           = false;
    static inline bool mutant_full_publish_at_commit = false;   // a sliced commit rebuilds the snapshot in one frame
    static inline bool mutant_resource_reset         = false;   // any resource edit rebuilds every row, as before A3h
    static inline bool mutant_map_publish_on_pump    = false;   // agent_parity_tests: a new document waits for the next pump
    static inline bool mutant_background_runs_now  = false;   // a background apply runs inside the open batch
    static inline bool mutant_no_geometry_resync   = false;   // rows keep the bounds read before the viewport had geometry

private:
    void scope_handles();   // on a generation change, handles follow the open level
    void drop_batch_names();
    struct QueuedEdit {
        std::string                          args;
        std::shared_ptr<std::atomic<bool>>   cancel;
        std::function<void(mcp::ToolResult)> done;
    };
    struct ActiveEdit {
        std::unique_ptr<EditRun>             run;
        std::shared_ptr<std::atomic<bool>>   cancel;
        std::function<void(mcp::ToolResult)> done;
        bool                                 ops_done{};
        std::optional<mcp::ToolResult>       reply;   // set while a rolled-back run unwinds; sent when it is done
    };
    void conclude(mcp::ToolResult);   // answers now, or once the run's rollback has unwound
    void run_deferred();
    std::vector<SliceCost> last_slices_;
    std::atomic<std::size_t> publish_rows_read_{0};
    void start_edit(QueuedEdit);
    void advance_edit();   // at most one slice or one start per frame
    void close_edit(mcp::ToolResult);
    struct Shared {
        std::atomic<bool>     dirty{false};
        bool                  batch_open{};
        std::vector<model::SceneDelta> pending;   // since the last publish; main thread
        std::function<void()> publish;   // cleared when the Bridge goes; the controller's listener outlives it
    };

    ui::EditorController&                controller_;
    mcp::MainQueue&                      queue_;
    ApprovalQueue                        approvals_;
    const render::LiveScene*             live_{};
    bool                                 user_edit_{};
    std::shared_ptr<Shared>              shared_ = std::make_shared<Shared>();
    mutable std::mutex                   mutex_;
    std::shared_ptr<const SceneSnapshot> snapshot_;
    DocVer                               ver_;
    std::string                          map_name_;
    u64                                  map_gen_{~u64{0}};
    mutable std::map<std::string, std::pair<u64, std::string>, std::less<>> session_maps_;   // session -> gen, map it last saw
    u64                                  handles_gen_{~u64{0}};
    std::uint64_t                        edit_stages_{};
    u64                                  live_serial_{~u64{0}};   // the live scene's geometry_serial the rows were read at
    bool                                 reread_rows_{};
    std::size_t                          pending_at_batch_{};
    std::vector<std::function<void()>>   deferred_;
    std::deque<ActivityLine>             activity_;
    bool                                 batch_open_{};
    const std::thread::id                main_thread_ = std::this_thread::get_id();   // the Bridge is made on the main thread
    DocVer                               names_ver_{~u64{0}, ~u64{0}};   // guarded by mutex_, with the two below
    foundation::IdNamerSources           names_;       // the last read_names_now, naming the document at names_ver_
    std::optional<foundation::IdNamerSources> batch_names_;
    CostModel                            costs_;
    double                               with_deltas_ms_{};       // guarded by mutex_, with the one below
    double                               max_with_deltas_ms_{};
    std::chrono::steady_clock::time_point costs_saved_{std::chrono::steady_clock::now()};
    std::deque<QueuedEdit>               waiting_edits_;
    std::unique_ptr<ActiveEdit>          edit_;
};

template <class T>
MainResult<T> Bridge::on_main(std::function<Result<T>(ui::EditorController&)> fn, double, mcp::MainCost tag) {
    auto          promise = std::make_shared<std::promise<Result<T>>>();
    MainResult<T> future  = promise->get_future();
    queue_.post({[this, promise, fn = std::move(fn)] { promise->set_value(fn(controller_)); },
                 [promise](mcp::MainQueue::Outcome) {
                     promise->set_value(Result<T>(std::vector<Diagnostic>{
                         Diagnostic{Severity::Blocking, "E_BUSY", "The editor did not run the call; nothing was applied"}}));
                 },
                 nullptr, tag});
    return future;
}

}  // namespace echo::agent
