#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>

#include <echo/mcp/tool.hpp>

namespace echo::mcp {

// What a main-thread item is for, so the time each holds the UI thread is kept per purpose (OWNERFIX6 I4).
enum class MainCost : u8 { Other, FindOwned, EditFollow };
inline constexpr std::size_t kMainCostTags = 3;

// One tag's items since the last MainQueue::reset_costs().
struct MainCostStats {
    u64    items{};
    double max_total_ms{};
    double max_own_ms{};       // the longest item with its edit-follow time taken out
    double edit_follow_ms{};   // summed over the items
};
using MainCostTable = std::array<MainCostStats, kMainCostTags>;

// Marks edit-follow work (following the drawn surface, launching a collision build) inside a main-thread item, so
// the item's own time leaves it out. A mark inside another counts once.
class ScopedEditFollow {
public:
    ScopedEditFollow() noexcept;
    ~ScopedEditFollow();
    ScopedEditFollow(const ScopedEditFollow&)            = delete;
    ScopedEditFollow& operator=(const ScopedEditFollow&) = delete;

private:
    std::chrono::steady_clock::time_point start_;
    bool                                  outer_;
};

// The main-thread apply queue (MCP_DESIGN 5): any thread posts, the editor's frame loop pumps. Bounded, and
// posting never blocks. A3's Bridge::on_main builds on run_on_main below.
class MainQueue {
public:
    enum class Outcome : u8 { Ran, Cancelled, Closed, Full, TimedOut };
    // An item's claim moves once, by compare-exchange: Pending -> Running (the pump, just before run) or
    // Pending -> Abandoned (the waiter giving up). Started work always completes and is reported as Ran.
    enum Claim : u8 { Pending, Running, Abandoned };

    struct Item {
        std::function<void()>                    run;
        std::function<void(Outcome)>             drop;        // called instead of run when the item never runs
        std::shared_ptr<std::atomic<u8>>         claim;       // null: the item cannot be abandoned
        MainCost                                 cost{MainCost::Other};
    };

    explicit MainQueue(std::size_t capacity = 64) : capacity_(capacity) {}
    ~MainQueue() { close(); }

    void post(Item item);
    // Main thread only. Runs items until the queue is empty or `budget` is spent (at least one item runs).
    // An empty queue costs one atomic load.
    void pump(std::chrono::microseconds budget);
    // Main thread. Runs the front item only if its cost tag is `tag`, through the same claim, drop and cost record
    // as pump(); returns whether an item ran (a cancelled claim counts as run: it was taken off the queue). Never
    // runs a second item.
    bool run_front_if(MainCost tag);
    // Drops everything queued and every later post with Outcome::Closed. Call before joining threads that wait.
    void close();
    // Called after each successful post, e.g. to wake a frame loop that sleeps in WaitMessage.
    void set_wake(std::function<void()> wake) { wake_ = std::move(wake); }
    // The items pumped since the last reset_costs(), per MainCost. Any thread.
    MainCostTable costs() const;
    void          reset_costs();

    // Must-fail switch for mcp_core: a waiter gives up even while its item runs (the M1 double apply).
    static inline bool mutant_abandon_running = false;

private:
    std::size_t             capacity_;
    std::mutex              mutex_;
    std::deque<Item>        items_;
    std::atomic<std::size_t> size_{0};
    bool                    closed_{};
    std::function<void()>   wake_;
    mutable std::mutex      costs_mutex_;
    MainCostTable           costs_{};
    void record_cost(MainCost, double total_ms, double edit_follow_ms);
    void run_claimed(Item&);
};

template <class T>
struct MainReply {
    MainQueue::Outcome outcome{MainQueue::Outcome::Closed};
    std::optional<T>   value;
};

// For dispatch workers: posts `fn`, then waits for it, giving up when the call is cancelled or `timeout` passes.
// A given-up item that has not started is skipped by the pump, so a timed-out request never runs late. An item the
// pump already started is waited for, however long it takes, and reported as Ran: it was applied.
template <class T>
MainReply<T> run_on_main(MainQueue& queue, const CallContext& ctx, std::function<T()> fn, std::chrono::milliseconds timeout) {
    auto promise   = std::make_shared<std::promise<MainReply<T>>>();
    auto claim     = std::make_shared<std::atomic<u8>>(MainQueue::Pending);
    std::future<MainReply<T>> reply = promise->get_future();
    queue.post({[promise, fn = std::move(fn)] { promise->set_value({MainQueue::Outcome::Ran, fn()}); },
                [promise](MainQueue::Outcome why) { promise->set_value({why, std::nullopt}); },
                claim});
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    constexpr auto kCancelPoll = std::chrono::milliseconds(10);
    for (;;) {
        if (reply.wait_for(kCancelPoll) == std::future_status::ready) return reply.get();
        const bool cancelled = ctx.cancelled && ctx.cancelled->load();
        if (cancelled || std::chrono::steady_clock::now() >= deadline) {
            u8 expected = MainQueue::Pending;
            if (claim->compare_exchange_strong(expected, MainQueue::Abandoned) || MainQueue::mutant_abandon_running) {
                return {cancelled ? MainQueue::Outcome::Cancelled : MainQueue::Outcome::TimedOut, std::nullopt};
            }
            return reply.get();
        }
    }
}

}  // namespace echo::mcp
