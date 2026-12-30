#pragma once
#include "shell.hpp"

namespace echo::shell {

// ui_kit.hpp (P0) defines it; the opaque declaration needs its underlying type to match.
namespace kit {
enum class Size : u8;
}

// The status bar's "n out of date" lighting chip.
void draw_lighting_status_chip(Shell&);
// "Show out-of-date lighting", the hatch toggle, as a toolbar button of `size`.
void draw_stale_lighting_toggle(Shell&, kit::Size);
// The Light mode toolbar: the bake scope segments, Bake, the "Needs bake · Bake this" chip, the hatch toggle and
// the running jobs. Every control runs what its bake-chevron twin runs.
void draw_light_toolbar(Shell&);
// The scope segments and Bake, shared by the toolbar and the Lighting panel's Bake card.
void draw_bake_scope_controls(Shell&);
// The chip's text for `stale` out-of-date objects (null before the bake controller has compared), cached so a
// steady frame formats nothing. `needs_bake` says which tone it takes.
const char* lighting_chip_text(bool checked, std::size_t stale, bool* needs_bake);
// --light-mutant chip-stale: the chip keeps the first text it formatted. segment-whole: the segments' Bake always
// bakes the whole level. chip-no-frame: a click on the out-of-date item selects without framing. bake-this-row: the
// toolbar's "Needs bake · Bake this" starts a second row, which the strip clips. no-preview: the "Preview baked-only
// lights" toggle never reaches the renderer.
enum class LightMutant : u8 { None, ChipStale, SegmentWhole, ChipNoFrame, BakeThisRow, NoPreview };

// "Preview baked-only lights" (on by default: the editor shows everything). The viewport also draws each Baked
// only light the bound lightmap does not hold; setting it repacks the viewport's light list at once.
bool baked_only_preview_shown();
void set_baked_only_preview_shown(Shell&, bool);
// Each frame (tick_bake): hands the renderer the bound lightmap's baked-only lights when the lightmap or the
// toggle changed. O(1) otherwise.
void sync_baked_only_preview(Shell&);
// "Previewing 3 baked-only lights: in game they show after a bake"; null while none is previewed.
const char* baked_only_preview_chip();
LightMutant light_mutant();

}  // namespace echo::shell
