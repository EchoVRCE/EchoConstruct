#pragma once

// The Console's line store and its filtered view. Lines are numbered absolutely from the first line
// ever pushed, so a reader can tell exactly how many lines left the front since it last looked.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace echo::ui {

inline constexpr std::size_t kConsoleLogLimit = 5000;

template <class Line>
class CappedLog {
public:
    explicit CappedLog(std::size_t limit = kConsoleLogLimit) : limit_(std::max<std::size_t>(limit, 1)) {}

    void push(Line line) {
        if (lines_.size() >= limit_) drop_front(std::max<std::size_t>(limit_ / 10, 1));
        lines_.push_back(std::move(line));
    }
    void clear() { drop_front(lines_.size()); }

    std::uint64_t trimmed() const noexcept { return trimmed_; }   // lines ever dropped from the front
    std::uint64_t end_number() const noexcept { return trimmed_ + lines_.size(); }
    const Line&   at_number(std::uint64_t number) const { return lines_[static_cast<std::size_t>(number - trimmed_)]; }

    std::size_t size() const noexcept { return lines_.size(); }
    bool        empty() const noexcept { return lines_.empty(); }
    const Line& back() const { return lines_.back(); }
    auto        begin() const noexcept { return lines_.begin(); }
    auto        end() const noexcept { return lines_.end(); }

private:
    void drop_front(std::size_t count) {
        lines_.erase(lines_.begin(), lines_.begin() + static_cast<std::ptrdiff_t>(count));
        trimmed_ += count;
    }

    std::size_t       limit_;
    std::vector<Line> lines_;
    std::uint64_t     trimmed_{};
};

// The numbers of the lines that pass a filter, extended incrementally each frame.
class FilteredLogIndex {
public:
    // `filter_key` identifies the filter; when it changes the whole log is scanned again.
    template <class Line, class Passes>
    void refresh(const CappedLog<Line>& log, unsigned filter_key, Passes passes) {
        if (filter_key != filter_key_) {
            numbers_.clear();
            scanned_ = 0;
            filter_key_ = filter_key;
        }
        const std::uint64_t first = log.trimmed();
        numbers_.erase(numbers_.begin(), std::lower_bound(numbers_.begin(), numbers_.end(), first));
        scanned_ = std::max(scanned_, first);
        for (; scanned_ < log.end_number(); ++scanned_) {
            if (passes(log.at_number(scanned_))) numbers_.push_back(scanned_);
        }
    }

    const std::vector<std::uint64_t>& numbers() const noexcept { return numbers_; }

private:
    std::vector<std::uint64_t> numbers_;
    std::uint64_t              scanned_{};
    unsigned                   filter_key_{~0u};
};

}  // namespace echo::ui
