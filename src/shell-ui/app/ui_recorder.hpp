// The UI recorder (UI_DESIGN §7.1): while a selftest records, every ImGui item that reports its label (ItemInfo,
// window items excluded) is kept with its root window, both normalised the way the inventory keys are. Storage is
// fixed (kMaxItems slots, a kPoolBytes char pool); nothing is allocated, and a full table or pool is reported,
// never dropped silently. Without ECHO_UI_TEST_HOOKS the hooks do not exist: built() is false and nothing records.
#pragma once

#include <cstddef>

namespace echo::shell::ui_recorder {

inline constexpr int         kMaxItems = 8192;
inline constexpr std::size_t kPoolBytes = 256 * 1024;

struct Item {
    const char* window;   // the root window's name, normalised
    const char* label;    // normalised
    unsigned    id;
};

bool built();

// Clears the capture and turns ImGui's item hooks on for the current context. `install_hooks` false leaves the
// no-op hooks in place (the hooks-off must-fail), so nothing is recorded.
void start(bool install_hooks = true);
void stop();

int         count();       // items kept
int         attempted();   // items seen, kept or not
bool        pool_full();
const Item& item(int index);

// The inventory label rule: leading icon glyphs dropped, a "##" suffix cut (a label that is only "##id" keeps it),
// spaces trimmed, each run of digits made "#". Writes at most out_size - 1 chars; returns false if it truncated.
bool normalise(const char* label, char* out, std::size_t out_size);

}  // namespace echo::shell::ui_recorder
