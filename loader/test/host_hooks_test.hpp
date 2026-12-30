#pragma once

// D2c P2a: the detours driven with simulated engine calls, and EngineProbe over a fake resource
// manager. The block exit and the notice box are P2b's (host_block_test.cpp).

struct HooksTally {
    int checks = 0;
    int failures = 0;
};

HooksTally test_d2c_hooks();
