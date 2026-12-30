#pragma once

#include <cstddef>

// D2c packet P1a: the format-2 manifest reader (design section 10.2), the redirect tables and hot path
// (section 6), the same-level pick (section 4.2), the zero-allocation and speed gates (section 1.3).

struct RedirectTally {
    int checks = 0;
    int failures = 0;
};

RedirectTally test_d2c_redirect();

// Every operator new of this binary so far (the counter lives in host_redirect_test.cpp).
std::size_t host_allocation_count() noexcept;
