#pragma once

// Why a level's lookup found no usable solved lighting (LIGHTING-FIT-SHIP 4.4, miss classification). The first
// matching row wins; ui::classify_lighting_miss (ui/lighting_derivation.hpp) decides, ui::lighting_miss_text words it.

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

enum class LightingMiss : u8 {
    ShippedMissing,      // no fits.tsv in the install
    ShippedUnreadable,   // fits.tsv, or a fitted level's file, does not read or is not current
    BuildMismatch,       // the manifest's fit method, baker or key scheme is not this build's
    LawMissing,          // data\bake_calibration.tsv is missing, unreadable or has no '*' row
    LawChanged,          // the manifest's law key is not law_fit_key(this law)
    NeverSolved,         // no row for the level
    GameFilesDiffer,     // the row's stock lightmap digest is not this PC's
    NotSolvedAtBuild,    // the row is unsolved
    CannotCalibrate,     // the row is refused, or this session's solve declined it
    MapWithoutValues,    // the row is solved: its light values go into new maps, and this map was made without them
};

}  // namespace echo::ui
