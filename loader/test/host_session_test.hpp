#pragma once

// D2c P1b: stock roles table, OriginLog, LevelSession (classifier, live-set transitions, sweep and
// conflict, withdrawal on unload, the per-live-set table cache, publication under concurrent readers).

struct SessionTally {
    int checks = 0;
    int failures = 0;
};

SessionTally test_d2c_session();
