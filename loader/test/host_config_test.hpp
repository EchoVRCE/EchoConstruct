#pragma once

// D2c P5L: the JsonConfig key swap. The game's own lookup runs in a fake image, hooked through
// HookSet with its RIP-relative prologue load relocated; the relocator's byte vectors and refusals.

#include "echo_hook.hpp"

struct ConfigTally {
    int checks = 0;
    int failures = 0;
};

ConfigTally test_d2c_config();

// --verify-exe: the lookup body the host test runs, and the relocation of its prologue, against the
// pinned binary on disk.
bool verify_config_sites(const echo::loader::ByteSource& exe);
