#pragma once
#include <algorithm>
#include <cstddef>
#include <exception>
#include <thread>
#include <vector>

namespace echo::foundation {

// How many ranges parallel_ranges splits `n` items into for `threads`: at most one per thread, none empty.
inline std::size_t range_count(std::size_t n, unsigned threads) noexcept {
    return std::min<std::size_t>(n, std::max(threads, 1u));
}

// Calls fn(range, begin, end) once per contiguous range of [0, n), range r lying before range r + 1, on up to
// `threads` threads (the caller's among them), and returns once every call has. The first exception in range order
// is rethrown after all have finished.
template <class Fn>
void parallel_ranges(std::size_t n, unsigned threads, Fn&& fn) {
    const std::size_t ranges = range_count(n, threads);
    if (ranges == 0) return;
    if (ranges == 1) {
        fn(std::size_t{0}, std::size_t{0}, n);
        return;
    }
    const auto begin_of = [n, ranges](std::size_t r) { return n * r / ranges; };
    std::vector<std::exception_ptr> errors(ranges);
    {
        std::vector<std::jthread> workers;   // joined before `errors` is read, also when a thread will not start
        workers.reserve(ranges - 1);
        for (std::size_t r = 1; r < ranges; ++r)
            workers.emplace_back([&, r] {
                try {
                    fn(r, begin_of(r), begin_of(r + 1));
                } catch (...) {
                    errors[r] = std::current_exception();
                }
            });
        try {
            fn(std::size_t{0}, std::size_t{0}, begin_of(1));
        } catch (...) {
            errors[0] = std::current_exception();
        }
    }
    for (const std::exception_ptr& e : errors)
        if (e) std::rethrow_exception(e);
}

}  // namespace echo::foundation
