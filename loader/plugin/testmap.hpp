#pragma once

// Used by the DLLs only with -DECHO_LOADER_TEST_SWITCHES=ON; a release build has none of it.

// Test automation for the editor's test launch (LoaderHost::testmap): ECHO_TESTMAP_PRESS presses named
// screen buttons with no player, and ECHO_TESTMAP_TEXTS logs canvas texts around each press.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "prologue_guard.hpp"

namespace echo::maploader::testmap {

// Test presses (ECHO_TESTMAP_PRESS, honoured only with ECHOMAPS_TESTMAP=1): the per-frame pass over the
// CR15PointerInteractBehavior entries is held in a slot in .rdata.
// list +0x18 u16 count, +0x20 entries of 128 bytes; each entry goes through one function, which reads
// owner +0x48, the element's prim row +0x50 (its +0 is the element name, +96 its index), hover state
// +0x70 (2 = hovered), press state +0x72 (2 = pressed) and the idle countdown +0x74 (f32), and fires
// a state with (owner, entry, delegate symbol, 1). Each symbol is a u64 followed by
// "OlPrEfIx" and its name.
inline constexpr std::uint32_t kRvaPointerPassSlot = 0x16D3850u;
inline constexpr std::uint32_t kRvaPointerPass = 0x126A50u;
inline constexpr std::uint32_t kRvaFireDelegate = 0x7269F0u;
inline constexpr std::uint32_t kRvaHoverSymbol = 0x1CA0FD8u;
inline constexpr std::uint32_t kRvaPressSymbol = 0x1CA1010u;
inline constexpr std::uint32_t kRvaReleaseSymbol = 0x1CA1048u;
inline constexpr loader::PrologueGuard kFireDelegateGuard = loader::prologue_guard(kRvaFireDelegate, false);
inline constexpr std::size_t   kPointerEntryBytes = 128;
inline constexpr std::size_t   kPointerOwnerOff = 0x48, kPointerPrimOff = 0x50, kPointerHoverOff = 0x70,
                               kPointerPressOff = 0x72, kPointerIdleTimerOff = 0x74;
struct PressRequest {
    std::uint64_t element = 0;
    std::uint32_t delay_ms = 0;   // after the element's behaviour first shows up in the pass
    bool operator==(const PressRequest&) const = default;
};
inline constexpr std::size_t kMaxPresses = 8;
// "<16 hex digits>@<whole seconds>" items separated by commas, e.g. "2f0b8e0ef26293e0@20". Empty when
// any item is malformed, an element is zero, an item is repeated, or there are more than kMaxPresses. An element
// named again at another time is pressed again then.
std::vector<PressRequest> parse_presses(std::wstring_view spec);

// ECHO_TESTMAP_TEXTS, read only when presses are armed: "<16 hex digits>[,...]" text elements whose canvas text is
// logged on every canvas of the pass before each press and a second after its release. Empty when any item is
// malformed, zero or repeated, or there are more than kMaxPresses.
std::vector<std::uint64_t> parse_text_watch(std::wstring_view spec);

// A canvas instance (the pointer entry's owner) as the SetText2Node writer reads it: element count
// +192 (u32, ~0 for none), rows +144 of 224 bytes; a row's +0 is its name symbol, +8 its kind (1 = text), +144 its
// string slot and +148 its capacity. The string pool at +616 holds u32 offsets at +0 into the bytes at +56.
inline constexpr std::size_t kCanvasRowCountOff = 192, kCanvasRowsOff = 144, kCanvasRowBytes = 224, kCanvasRowKindOff = 8,
                             kCanvasRowSlotOff = 144, kCanvasRowCapacityOff = 148, kCanvasPoolOff = 616,
                             kCanvasPoolBytesOff = 56;
inline constexpr std::uint32_t kCanvasTextKind = 1, kCanvasMaxRows = 4096;
// The text `element` shows on `canvas`, cut at its capacity; nullopt when the canvas has no text element of that name.
std::optional<std::string> canvas_text(const std::uint8_t* canvas, std::uint64_t element);

}  // namespace echo::maploader::testmap
