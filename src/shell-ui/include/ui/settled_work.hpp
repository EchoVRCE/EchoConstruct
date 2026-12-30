#pragma once
// A result worked out from the document on a worker, for a caller that asks every frame. The last result stays until a
// newer one is ready; work starts once the edits pause, and a result for an older edit is dropped. One thread only.
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <utility>

namespace echo::ui {

template <class Stamp, class Result>
class SettledWork {
public:
    using Clock = std::chrono::steady_clock;
    using Shared = std::shared_ptr<const Result>;
    static constexpr std::chrono::milliseconds kPause{250};

    // Null until the first result. `start` returns a std::future<Shared> for the document as it is now.
    template <class Start>
    const Shared& tick(const Stamp& stamp, Clock::time_point now, Start&& start) {
        if (running_.valid() && running_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            Shared done = running_.get();
            if (running_for_ == stamp) put(stamp, std::move(done));
        }
        if (seen_ != stamp) {
            since_ = seen_ ? now : now - kPause;   // the first look need not wait
            seen_ = stamp;
        }
        if (updating(stamp) && !running_.valid() && now - since_ >= kPause) {
            running_for_ = stamp;
            running_ = start();
        }
        return result_;
    }
    bool updating(const Stamp& stamp) const { return result_ == nullptr || result_for_ != stamp; }
    const Shared& last() const { return result_; }
    void put(const Stamp& stamp, Shared result) {
        result_ = std::move(result);
        result_for_ = stamp;
    }
    // Another document: its predecessor's result must not show.
    void clear() {
        result_.reset();
        result_for_.reset();
        seen_.reset();
    }

private:
    Shared               result_;
    std::optional<Stamp> result_for_, running_for_, seen_;
    std::future<Shared>  running_;
    Clock::time_point    since_{};
};

}  // namespace echo::ui
