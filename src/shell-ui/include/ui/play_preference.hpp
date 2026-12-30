#pragma once
// Preferences' Play, Bake and Experimental switches as the assistant's `play_preferences` entity sees them. The
// agent's reads run on its workers, so the editor publishes the switches every frame; a write (main thread) leaves a
// request that the editor applies the way the Preferences row does, saved like the user's own change.
#include <atomic>
#include <cstddef>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

enum class PlayPref : u8 { BakeBeforePlay, FullRebakeOnExport, AllowUnbakedMovables, CheckGameVersion };
inline constexpr std::size_t kPlayPrefCount = 4;

constexpr u8 play_pref_bit(PlayPref pref) { return static_cast<u8>(1u << static_cast<u8>(pref)); }

struct PlayPrefSlots {
    std::atomic<u8>  published{};
    std::atomic<u16> requested{};   // low byte: the switches asked for; high byte: their values
};
inline PlayPrefSlots& play_pref_slots() {
    static PlayPrefSlots slots;
    return slots;
}

inline void publish_play_prefs(u8 on_bits) { play_pref_slots().published.store(on_bits, std::memory_order_relaxed); }

// What a read sees: a request the editor has not applied yet, else the published switch.
inline bool play_pref(PlayPref pref) {
    const u8  bit = play_pref_bit(pref);
    const u16 asked = play_pref_slots().requested.load(std::memory_order_relaxed);
    if ((asked & bit) != 0) return ((asked >> 8) & bit) != 0;
    return (play_pref_slots().published.load(std::memory_order_relaxed) & bit) != 0;
}

inline void request_play_pref(PlayPref pref, bool on) {
    const u16 bit = play_pref_bit(pref);
    u16       asked = play_pref_slots().requested.load(std::memory_order_relaxed);
    u16       next{};
    do {
        next = static_cast<u16>((asked | bit) & ~(bit << 8));
        if (on) next = static_cast<u16>(next | (bit << 8));
    } while (!play_pref_slots().requested.compare_exchange_weak(asked, next, std::memory_order_relaxed));
}

struct PlayPrefRequest {
    u8 mask{};
    u8 values{};
};
inline PlayPrefRequest take_play_pref_requests() {
    const u16 asked = play_pref_slots().requested.exchange(0, std::memory_order_relaxed);
    return {static_cast<u8>(asked & 0xff), static_cast<u8>(asked >> 8)};
}

}  // namespace echo::ui
