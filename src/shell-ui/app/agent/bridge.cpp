#include "bridge.hpp"

#include <algorithm>
#include <limits>
#include <unordered_map>
#include <utility>

#include <echo/foundation/key_text.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/mcp/json.hpp>
#include <echo/renderer/live_scene.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>

#include "tools.hpp"

namespace echo::agent {
namespace {
thread_local bool t_in_main_pump = false;
}  // namespace

bool in_main_pump() noexcept { return t_in_main_pump; }

namespace {
// Restores the outer value, so a pump nested inside an on_main body leaves the outer one marked.
struct InPump {
    bool outer = t_in_main_pump;
    InPump() noexcept { t_in_main_pump = true; }
    ~InPump() { t_in_main_pump = outer; }
};
}  // namespace

std::shared_ptr<const SceneSnapshot> build_snapshot(const ui::EditorController& c, DocVer ver, const render::LiveScene* live) {
    if (!c.session().is_open()) return SceneSnapshot::from_rows(ver, {});
    const DocumentRowSource source(c.document(), live, editor_handles(), ver, &c);
    return SceneSnapshot::from_rows(ver, source.all_rows(), source.materials());
}

Bridge::Bridge(ui::EditorController& c, mcp::MainQueue& q, const render::LiveScene* live) : controller_(c), queue_(q) {
    live_ = live;
    std::weak_ptr<Shared> weak = shared_;
    controller_.subscribe([weak](std::span<const model::SceneDelta> deltas) {
        const std::shared_ptr<Shared> s = weak.lock();
        if (!s) return;
        s->pending.insert(s->pending.end(), deltas.begin(), deltas.end());
        const bool replaced = std::ranges::any_of(deltas, [](const model::SceneDelta& d) { return d.kind == model::DeltaKind::Reset; });
        // Reads take the snapshot off the main thread: one taken before the next pump would answer with the old map's gen.
        if (replaced && !s->batch_open && s->publish && !mutant_map_publish_on_pump) {
            s->publish();
        } else if (!s->batch_open) {
            s->dirty.store(true);
        } else if (mutant_publish_inside_batch && s->publish) {
            s->publish();
        }
    });
    shared_->publish = [this] { publish_now(); };
    publish_now();
}

Bridge::~Bridge() {
    controller_.set_edit_lock(false);
    if (edit_) close_edit(edit_->run->cancel());
    for (QueuedEdit& q : waiting_edits_) q.done(mcp::retryable_error("E_BUSY", "The agent server is shutting down; nothing was applied"));
    waiting_edits_.clear();
    costs_.save();
    shared_->publish = nullptr;
}

mcp::ToolResult Bridge::call_edit(const mcp::CallContext& ctx, std::string args) {
    constexpr auto kStartTimeout = std::chrono::seconds(30);
    constexpr auto kPoll         = std::chrono::milliseconds(10);
    auto promise = std::make_shared<std::promise<mcp::ToolResult>>();
    auto claim   = std::make_shared<std::atomic<u8>>(mcp::MainQueue::Pending);
    auto cancel  = std::make_shared<std::atomic<bool>>(false);
    std::future<mcp::ToolResult> reply = promise->get_future();
    queue_.post({[this, promise, cancel, args = std::move(args)]() mutable {
                     waiting_edits_.push_back({std::move(args), cancel, [promise](mcp::ToolResult r) { promise->set_value(std::move(r)); }});
                 },
                 [promise](mcp::MainQueue::Outcome why) {
                     promise->set_value(why == mcp::MainQueue::Outcome::Full
                                            ? mcp::retryable_error("E_BUSY", "The editor's agent queue is full", "Retry after 250 ms.")
                                            : mcp::retryable_error("E_BUSY", "The editor did not run the call; nothing was applied"));
                 },
                 claim});
    const auto deadline = std::chrono::steady_clock::now() + kStartTimeout;
    for (;;) {
        if (reply.wait_for(kPoll) == std::future_status::ready) return note_map_change(ctx, reply.get());
        if (cancel->load()) continue;   // asked already: the rollback answers
        const bool cancelled = ctx.cancelled && ctx.cancelled->load();
        if (!cancelled && std::chrono::steady_clock::now() < deadline) continue;
        u8 expected = mcp::MainQueue::Pending;
        if (claim->compare_exchange_strong(expected, mcp::MainQueue::Abandoned)) {
            return cancelled ? mcp::retryable_error("E_CANCELLED", "Cancelled before the editor ran it")
                             : mcp::retryable_error("E_BUSY", "The editor did not start the call within 30 s; nothing was applied", "Retry after 1000 ms.");
        }
        // The editor has the call: it completes, or rolls back on cancel, and answers either way.
        if (cancelled) cancel->store(true);
    }
}

std::optional<Bridge::EditProgress> Bridge::edit_progress() const {
    if (!edit_ || !controller_.edit_locked()) return std::nullopt;
    return EditProgress{edit_->run->label(), edit_->run->done(), edit_->run->total()};
}

bool Bridge::edit_unwinding() const { return edit_ && edit_->run->unwinding(); }

void Bridge::cancel_edit() {
    if (edit_) edit_->cancel->store(true);
}

void Bridge::start_edit(QueuedEdit q) {
    if (q.cancel->load()) {
        q.done(mcp::retryable_error("E_CANCELLED", "Cancelled before the editor ran it"));
        return;
    }
    auto run = std::make_unique<EditRun>(*this);
    if (std::optional<mcp::ToolResult> answered = run->start(q.args)) {
        q.done(std::move(*answered));
        return;
    }
    const bool   sliced = !run->dry_run() && !mutant_no_slicing && run->estimate_ms() > CostModel::kUnsplitMs;
    const double budget = run->dry_run() || mutant_no_slicing ? std::numeric_limits<double>::infinity()
                          : sliced                            ? CostModel::kSliceMs
                                                              : CostModel::kUnsplitMs;
    edit_ = std::make_unique<ActiveEdit>(ActiveEdit{std::move(run), std::move(q.cancel), std::move(q.done)});
    if (sliced) edit_->run->set_sliced();
    edit_->ops_done = edit_->run->step(budget);
    if (edit_->ops_done && !sliced) {
        close_edit(edit_->run->finish());
        return;
    }
    edit_->run->set_sliced();
    controller_.set_edit_lock(true);
    log("Agent: " + edit_->run->label() + " applying " + std::to_string(edit_->run->total()) + " ops over several frames", true);
}

void Bridge::advance_edit() {
    if (!edit_) {
        if (waiting_edits_.empty()) return;
        QueuedEdit next = std::move(waiting_edits_.front());
        waiting_edits_.pop_front();
        ++edit_stages_;
        start_edit(std::move(next));
        return;
    }
    if (edit_->reply) {
        if (controller_.previewing()) return;
        ++edit_stages_;
        if (edit_->run->unwind(CostModel::kSliceMs)) close_edit(std::move(*edit_->reply));
        return;
    }
    if (edit_->cancel->load()) {
        ++edit_stages_;
        controller_.set_edit_lock(false);
        conclude(edit_->run->cancel());
        return;
    }
    // The user's drag finishes first; its commit is refused under the lock and the preview reverts.
    if (controller_.previewing()) return;
    controller_.set_edit_lock(false);
    ++edit_stages_;
    // The commit (publish, validation, `then` reads) gets a frame of its own.
    if (edit_->ops_done) {
        conclude(edit_->run->finish());
        return;
    }
    edit_->ops_done = edit_->run->step(CostModel::kSliceMs);
    controller_.set_edit_lock(true);
}

void Bridge::conclude(mcp::ToolResult result) {
    if (!edit_->run->unwinding()) {
        close_edit(std::move(result));
        return;
    }
    // A rollback of a sliced run reverts a slice's worth of commands per frame under the lock, then answers.
    edit_->reply = std::move(result);
    controller_.set_edit_lock(true);
}

void Bridge::close_edit(mcp::ToolResult result) {
    const std::unique_ptr<ActiveEdit> closed = std::move(edit_);
    const std::span<const SliceCost> slices = closed->run->slices();
    last_slices_.assign(slices.begin(), slices.end());
    controller_.set_edit_lock(false);
    closed->done(std::move(result));
    constexpr auto kSaveEvery = std::chrono::seconds(60);
    if (std::chrono::steady_clock::now() - costs_saved_ > kSaveEvery) {
        costs_.save();
        costs_saved_ = std::chrono::steady_clock::now();
    }
}

std::shared_ptr<const SceneSnapshot> Bridge::snapshot() const {
    std::lock_guard lock(mutex_);
    return snapshot_;
}

DocVer Bridge::ver() const {
    std::lock_guard lock(mutex_);
    return ver_;
}

static std::string open_map_name(const ui::EditorController& c) {
    return c.session().is_open() ? c.session().settings().level_name : std::string();
}

void scope_handles_to_map(const ui::EditorController& c) { editor_handles().set_level(open_map_name(c)); }

void Bridge::scope_handles() {
    const u64 gen = controller_.document_generation();
    if (gen == handles_gen_) return;
    handles_gen_ = gen;
    scope_handles_to_map(controller_);
    std::string level = open_map_name(controller_);
    std::lock_guard lock(mutex_);
    map_name_ = std::move(level);
    map_gen_  = gen;
}

std::string Bridge::map_of(u64 gen) const {
    std::lock_guard lock(mutex_);
    return gen == map_gen_ ? map_name_ : std::string();
}

mcp::ToolResult Bridge::note_map_change(const mcp::CallContext& ctx, mcp::ToolResult r) const {
    if (r.is_error || ctx.session.empty()) return r;
    std::optional<mcp::Json> out = mcp::Json::parse(r.json);
    if (!out || !(*out)["ver"]["gen"].is_number()) return r;
    const u64   gen = static_cast<u64>((*out)["ver"]["gen"].as_number());
    std::string map = (*out)["ver"]["map"].as_string();
    std::lock_guard lock(mutex_);
    if (session_maps_.size() > 256) session_maps_.clear();
    auto [seen, first] = session_maps_.try_emplace(ctx.session, gen, map);
    if (first || seen->second.first == gen) return r;
    out->set("map_changed", "the open map changed since this session's last call (gen " + std::to_string(seen->second.first) + " " +
                                 seen->second.second + " -> gen " + std::to_string(gen) + " " + map +
                                 "); ids and versions from earlier answers may name other objects: read again");
    seen->second = {gen, std::move(map)};
    r.json = out->dump();
    return r;
}

void Bridge::publish_now() {
    scope_handles();
    // The deltas this publish takes already set `dirty`; left set, the next pump would bump ver for nothing.
    shared_->dirty.store(false);
    DocVer                               next;
    std::shared_ptr<const SceneSnapshot> previous;
    {
        std::lock_guard lock(mutex_);
        next     = {controller_.document_generation(), ver_.ver + 1};
        previous = snapshot_;
    }
    std::vector<model::SceneDelta>       deltas = std::exchange(shared_->pending, {});
    std::shared_ptr<const SceneSnapshot> snap;
    double                               deltas_ms = 0.0;
    const bool reread = std::exchange(reread_rows_, false);
    if (reread || !previous || previous->ver.gen != next.gen || !controller_.session().is_open()) {
        snap = build_snapshot(controller_, next, live_);
        publish_rows_read_.fetch_add(controller_.document().actors.size(), std::memory_order_relaxed);
    } else {
        // with_deltas re-reads the actors drawing a changed model (their bounds and slots move with its body).
        if (mutant_resource_reset)
            for (model::SceneDelta& d : deltas)
                if (d.kind == model::DeltaKind::ResourceChanged) d.kind = model::DeltaKind::Reset;
        const DocumentRowSource source(controller_.document(), live_, editor_handles(), next, &controller_);
        const auto deltas_start = std::chrono::steady_clock::now();
        snap = with_deltas(*previous, deltas, source);
        deltas_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - deltas_start).count();
        publish_rows_read_.fetch_add(source.rows_read(), std::memory_order_relaxed);
    }
    {
        std::lock_guard lock(mutex_);
        ver_      = next;
        snapshot_ = std::move(snap);
        with_deltas_ms_ += deltas_ms;
        max_with_deltas_ms_ = std::max(max_with_deltas_ms_, deltas_ms);
    }
    approvals_.note_version(next);
}

void Bridge::reset_main_costs() {
    queue_.reset_costs();
    std::lock_guard lock(mutex_);
    with_deltas_ms_ = max_with_deltas_ms_ = 0.0;
}

Bridge::MainCosts Bridge::main_costs() const {
    MainCosts out;
    out.by_tag = queue_.costs();
    std::lock_guard lock(mutex_);
    out.with_deltas_ms = with_deltas_ms_;
    out.max_with_deltas_ms = max_with_deltas_ms_;
    return out;
}

void Bridge::pump(ui::EditorController&, std::chrono::microseconds budget, FramePump mode) {
    const auto publish_if_dirty = [this] {
        if (shared_->dirty.load(std::memory_order_relaxed) && shared_->dirty.exchange(false)) publish_now();
    };
    publish_if_dirty();
    // An answered request starts before anything else the assistant sent may touch the map, and never on half a batch.
    if (!batch_open_ && !approvals_.idle()) {
        scope_handles();
        approvals_.cancel_unless_document(controller_.session().is_open(), controller_.document_generation());
        approvals_.pump();
    }
    // Applies held by a batch run the frame after it closes, so the commit frame pays for the commit only.
    if (!batch_open_ && !deferred_.empty()) {
        run_deferred();
        publish_if_dirty();
    }
    // The viewport fills a level's meshes after it opens, and adds meshes for new assets later: every row's bounds
    // come from them, so the rows are read again once the geometry has changed.
    if (!batch_open_ && live_ && live_->geometry_serial() != live_serial_ && !mutant_no_geometry_resync) {
        live_serial_ = live_->geometry_serial();
        reread_rows_ = true;
        publish_now();
    }
    scope_handles();
    // An answer given while a batch is open waits for the batch alone: the calls behind it wait too.
    const bool answer_first = batch_open_ && !approvals_.idle() && approvals_.answer_waits();
    if (!answer_first && (mode == FramePump::Items || perf::mutant("of6-gap-then-full-pump"))) {
        const InPump in_pump;
        queue_.pump(budget);
    }
    advance_edit();
}

bool Bridge::pump_gap_item() {
    if (perf::mutant("of6-gap-runs-bridge-pump")) {
        const auto ran = [this] {
            u64 items = 0;
            for (const mcp::MainCostStats& tag : queue_.costs()) items += tag.items;
            return items;
        };
        const u64 before = ran();
        pump(controller_, std::chrono::microseconds(0));
        return ran() != before;
    }
    scope_handles();   // a cheap generation compare: a document replaced in this turn's new_frame scopes handles first
    const InPump in_pump;
    return queue_.run_front_if(mcp::MainCost::FindOwned);
}

mcp::FrameWaitOptions Bridge::frame_wait_options() {
    return {.run_items = !perf::mutant("of6-no-idle-pump"), .check_frame = !perf::mutant("of6-idle-pump-ignores-frame")};
}

void Bridge::defer_background_apply(std::function<void()> apply) {
    if (batch_open_ && !mutant_background_runs_now) deferred_.push_back(std::move(apply));
    else apply();
}

foundation::IdNamerSources Bridge::read_names_now() {
    foundation::IdNamerSources names{ui::snapshot_id_names(controller_.document(), controller_.session().names()),
                                     ui::game_name_source(controller_.session().names_shared())};
    // Names taken mid-batch name a state ver_ does not describe yet, and a rollback would leave them cached.
    if (batch_open_) return names;
    std::lock_guard lock(mutex_);
    names_ver_ = ver_;
    names_     = names;
    return names;
}

void Bridge::drop_batch_names() {
    std::lock_guard lock(mutex_);
    batch_names_.reset();
}

std::optional<foundation::IdNamerSources> Bridge::batch_read_names() const {
    std::lock_guard lock(mutex_);
    return batch_names_;
}

void Bridge::begin_batch() {
    pending_at_batch_   = shared_->pending.size();
    batch_open_         = true;
    shared_->batch_open = true;
    // An edit never walks the document (snapshot_id_names is O(document), ~4 ms on the largest stock level). The batch
    // holds the names a read already took for this ver; after an unread change, a read asks the main thread instead.
    std::lock_guard lock(mutex_);
    if (names_ver_ == ver_) batch_names_ = names_;
}

void Bridge::end_batch(bool changed) {
    batch_open_         = false;
    shared_->batch_open = false;
    drop_batch_names();
    if (changed) {
        shared_->dirty.store(false);
        publish_now();
    } else {
        // A dry run or a rollback: the document is as it was before the batch; deltas queued before it stay.
        shared_->pending.resize(std::min(shared_->pending.size(), pending_at_batch_));
    }
}

void Bridge::end_batch_staged(const SceneSnapshot& before, const SceneSnapshot& staged, ChangeEntry merged, u32 first_new_resource) {
    bool   reusable = controller_.session().is_open() && !mutant_full_publish_at_commit;
    DocVer next;
    {
        std::lock_guard lock(mutex_);
        reusable = reusable && snapshot_.get() == &before && ver_.gen == controller_.document_generation();
        next     = {ver_.gen, ver_.ver + 1};
    }
    // The staged rows read bounds before the renderer took this batch's deltas: an edited model body (one some actor
    // draws, or one gone from the document) needs the full publish.
    const DocumentRowSource source(controller_.document(), live_, editor_handles(), next, &controller_);
    for (const model::SceneDelta& d : shared_->pending) {
        if (!reusable) break;
        if (d.kind == model::DeltaKind::Reset) reusable = false;
        if (d.kind != model::DeltaKind::ResourceChanged || static_cast<u32>(d.resource) >= first_new_resource) continue;
        const std::optional<std::vector<ActorId>> drawing = source.actors_drawing(d.resource);
        reusable = !mutant_resource_reset && drawing && drawing->empty();
    }
    publish_rows_read_.fetch_add(source.rows_read(), std::memory_order_relaxed);
    if (!reusable) {
        end_batch(true);
        return;
    }
    batch_open_         = false;
    shared_->batch_open = false;
    drop_batch_names();
    shared_->dirty.store(false);
    shared_->pending.clear();
    std::shared_ptr<const SceneSnapshot> snap = rebased(staged, before, next, std::move(merged));
    {
        std::lock_guard lock(mutex_);
        ver_      = next;
        snapshot_ = std::move(snap);
    }
    approvals_.note_version(next);
}

void Bridge::run_deferred() {
    std::vector<std::function<void()>> deferred = std::move(deferred_);
    deferred_.clear();
    for (std::function<void()>& apply : deferred) apply();
}

void Bridge::log(std::string text, bool ok) {
    constexpr std::size_t kKeep = 50;
    // Named once per line, on the main thread, so the Activity draw holds names, never hex (FWR-149 R4).
    std::string shown = perf::mutant("f6a1-log-raw")
                            ? std::move(text)
                            : ui::shown_key_text(foundation::KeyText(std::move(text)), controller_.session().names(), &controller_.document());
    std::lock_guard lock(mutex_);
    activity_.push_back({std::move(shown), ok});
    if (activity_.size() > kKeep) activity_.pop_front();
}

std::deque<ActivityLine> Bridge::activity() const {
    std::lock_guard lock(mutex_);
    return activity_;
}

}  // namespace echo::agent
