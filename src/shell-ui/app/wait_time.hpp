// The one form of every wait: what is happening, a bar, and the time left. The time comes from the share that is done,
// or from how long the same wait took the last time on this PC.
#pragma once

#include <string>
#include <string_view>

#include <ui/names.hpp>

namespace echo::shell {

struct JobView;

struct Wait {
    std::string key;              // names what is waited for; empty: how long it took is not kept
    double      seconds{-1.0};    // since it began; below 0: not known
    float       share{-1.f};      // that is done, 0 to 1; below 0: not known
};

struct WaitShown {
    float       progress{-1.f};   // below 0: nobody knows
    std::string words;            // "about 20 s left"
};
WaitShown wait_shown(const Wait&);
void      draw_wait(const ui::UserText& what, const Wait&);

// A wait ended the way it should. Kept for the next one.
void note_wait(std::string_view key, double seconds);

// The step the running Play or Export is at. Asked every frame, so it sees each step begin and end.
Wait job_wait(const JobView&, bool for_quest);

}  // namespace echo::shell
