#include <echo/mcp/main_queue.hpp>

namespace echo::mcp {

void MainQueue::post(Item item) {
    Outcome refused = Outcome::Ran;
    {
        std::lock_guard lock(mutex_);
        if (closed_) refused = Outcome::Closed;
        else if (items_.size() >= capacity_) refused = Outcome::Full;
        else {
            items_.push_back(std::move(item));
            size_.store(items_.size(), std::memory_order_release);
        }
    }
    if (refused != Outcome::Ran) {
        if (item.drop) item.drop(refused);
        return;
    }
    if (wake_) wake_();
}

namespace {
thread_local int    t_edit_follow_depth = 0;
thread_local double t_edit_follow_ms    = 0.0;

double ms_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
}  // namespace

ScopedEditFollow::ScopedEditFollow() noexcept : start_(std::chrono::steady_clock::now()), outer_(t_edit_follow_depth++ == 0) {}

ScopedEditFollow::~ScopedEditFollow() {
    --t_edit_follow_depth;
    if (outer_) t_edit_follow_ms += ms_since(start_);
}

MainCostTable MainQueue::costs() const {
    std::lock_guard lock(costs_mutex_);
    return costs_;
}

void MainQueue::reset_costs() {
    std::lock_guard lock(costs_mutex_);
    costs_ = {};
}

void MainQueue::record_cost(MainCost tag, double total_ms, double edit_follow_ms) {
    std::lock_guard lock(costs_mutex_);
    MainCostStats& s = costs_[static_cast<std::size_t>(tag)];
    ++s.items;
    s.max_total_ms = std::max(s.max_total_ms, total_ms);
    s.max_own_ms = std::max(s.max_own_ms, total_ms - edit_follow_ms);
    s.edit_follow_ms += edit_follow_ms;
}

void MainQueue::run_claimed(Item& item) {
    u8 expected = Pending;
    if (item.claim && !item.claim->compare_exchange_strong(expected, Running)) {
        if (item.drop) item.drop(Outcome::Cancelled);
        return;
    }
    // An item run by a pump nested in this one keeps its own edit-follow time.
    const double outer_follow = std::exchange(t_edit_follow_ms, 0.0);
    const auto   started      = std::chrono::steady_clock::now();
    item.run();
    record_cost(item.cost, ms_since(started), t_edit_follow_ms);
    t_edit_follow_ms = outer_follow;
}

void MainQueue::pump(std::chrono::microseconds budget) {
    if (size_.load(std::memory_order_acquire) == 0) return;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    do {
        Item item;
        {
            std::lock_guard lock(mutex_);
            if (items_.empty()) return;
            item = std::move(items_.front());
            items_.pop_front();
            size_.store(items_.size(), std::memory_order_release);
        }
        run_claimed(item);
    } while (std::chrono::steady_clock::now() < deadline);
}

bool MainQueue::run_front_if(MainCost tag) {
    if (size_.load(std::memory_order_acquire) == 0) return false;
    Item item;
    {
        std::lock_guard lock(mutex_);
        if (items_.empty() || items_.front().cost != tag) return false;
        item = std::move(items_.front());
        items_.pop_front();
        size_.store(items_.size(), std::memory_order_release);
    }
    run_claimed(item);
    return true;
}

void MainQueue::close() {
    std::deque<Item> dropped;
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        dropped.swap(items_);
        size_.store(0, std::memory_order_release);
    }
    for (Item& item : dropped)
        if (item.drop) item.drop(Outcome::Closed);
}

}  // namespace echo::mcp
