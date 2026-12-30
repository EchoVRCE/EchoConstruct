#pragma once

#include <echo_contracts.hpp>

#include <span>
#include <string>
#include <string_view>

namespace echo::render {

// W6-RENDER (ER-29): what the editor does about each renderer finding. RebuildDevice rebuilds the whole GPU chain in
// place (shell::rebuild_gpu); DegradeFeature turns that pass off for the session; SkipItem draws the placeholder and
// names the item once; InternalGuard is a check that needs no user action beyond the log.
enum class Recovery : u8 { RebuildDevice, DegradeFeature, SkipItem, InternalGuard };
struct RecoveryRow {
    std::string_view code;
    Recovery         how;
    std::string_view feature;   // DegradeFeature: the pass ("bloom"); SkipItem: what was unreadable
};

std::span<const RecoveryRow> recovery_table();          // one row per "RND." code under src/renderer, sorted by code
const RecoveryRow*           recovery_of(std::string_view code);   // binary search; null for a code with no row

// The sentence the editor shows: never a code number or HRESULT (those stay in the log detail). `item` names the
// object a SkipItem row is about ("Door A"); the other kinds ignore it.
std::string recovery_text(const RecoveryRow& row, std::string_view item = {});

// shell::rebuild_gpu calls this once the device, swapchain, heaps, ImGui backend and renderer are all back, so
// gpu_generation() (preview.hpp) moves only after a complete rebuild.
void bump_gpu_generation() noexcept;

// A value taken from the GPU chain (an ImTextureID, a descriptor handle) with the generation it was taken at: one
// integer compare per use, and a fresh acquire after a rebuild.
inline bool g_mutant_held_no_generation = false;   // render_recover6 must-fail: a held value never re-acquires
template <class T>
struct GpuHeld {
    T   value{};
    u64 generation{~u64{0}};

    template <class Acquire>
    const T& get(u64 now, Acquire&& acquire) {
        const bool never_taken = generation == ~u64{0};
        if (generation != now && (never_taken || !g_mutant_held_no_generation)) {
            value = acquire();
            generation = now;
        }
        return value;
    }
};

inline bool g_mutant_recovery_hex_text = false;   // render_recover6 must-fail: the user text carries the HRESULT
inline bool g_mutant_recovery_drop_row = false;   // render_recover6 must-fail: the table loses its last row

}  // namespace echo::render
