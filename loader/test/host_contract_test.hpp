#pragma once

// D2c packet PS: the frozen headers compile together, their constexpr rules hold, the shared fixtures
// parse, and (with --verify-exe) every D2c pin matches the binary on disk.

#include "prologue_guard.hpp"

struct ContractTally {
    int checks = 0;
    int failures = 0;
};

ContractTally test_d2c_contracts();
bool          verify_d2c_sites(const echo::loader::ByteSource& exe);
