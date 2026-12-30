#pragma once
// An edit made of many steps publishes when the scope ends: each publish validates the whole map. Inside another such
// edit it leaves publishing to that one.
#include <functional>
#include <utility>

namespace echo::ui {

class PublishOnce {
public:
    PublishOnce(bool& hold, std::function<void()> publish) : hold_(hold), publish_(std::move(publish)) {}
    PublishOnce(const PublishOnce&)            = delete;
    PublishOnce& operator=(const PublishOnce&) = delete;
    ~PublishOnce() {
        hold_ = was_held_;
        if (!was_held_) publish_();
    }

private:
    bool&                 hold_;
    std::function<void()> publish_;
    const bool            was_held_{std::exchange(hold_, true)};
};

}  // namespace echo::ui
