#pragma once

// Evidence of a user or agent action this frame (LIGHTING-FIT-SHIP 4.4, layer 1). Only the five friends below
// can make a valid one, each from its own input evidence; intent_refusal stamps it to the frame and thread it was
// made on, so a kept intent is refused from the next frame on. A frame tick holds none and can make none.

#include <string>

#include <echo/foundation/primitives.hpp>
#include <ui/names.hpp>

namespace echo::shell {

enum class Command : u8;   // commands.hpp, which pulls ImGui; echo_agent (the agent mint) builds without it

enum class SolveOrigin : u8 { Menu, LightPanel, Shortcut, Palette, Agent };

class UserIntent;
struct PaletteEntry;

namespace kit {
UserIntent ActionMenuItem(const ui::UserText& label, const ui::UserText& why_disabled);   // valid iff ImGui reported this item activated by input this frame
UserIntent ActionButton(const ui::UserText& label, const ui::UserText& why_disabled);   // valid iff ImGui reported this button pressed by input this frame
}  // namespace kit
UserIntent keymap_chord_pressed(Command);           // keymap.cpp: valid iff the chord was pressed this frame
UserIntent palette_accepted(const PaletteEntry&);   // command_palette.cpp: valid iff Enter/click accepted the entry this frame

}  // namespace echo::shell

namespace echo::agent {
shell::UserIntent agent_intent_for_request();   // content_jobs.cpp: valid iff called on the main thread
}  // namespace echo::agent

namespace echo::ui::testing {
struct UserIntentTestAccess;   // defined only in tests/support/user_intent_for_tests.hpp
}  // namespace echo::ui::testing

namespace echo::shell {

u64  intent_frame() noexcept;          // the one product frame counter
void advance_intent_frame() noexcept;  // once per frame, only from app_main.cpp's new_frame(); records the main thread
bool on_intent_thread() noexcept;      // true on the thread advance_intent_frame runs on

class UserIntent {
public:
    UserIntent(UserIntent&& o) noexcept : origin_(o.origin_), frame_(o.frame_), valid_(o.valid_) { o.valid_ = false; }
    UserIntent& operator=(UserIntent&& o) noexcept {
        origin_ = o.origin_;
        frame_ = o.frame_;
        valid_ = o.valid_;
        o.valid_ = false;
        return *this;
    }
    UserIntent(const UserIntent&) = delete;
    UserIntent& operator=(const UserIntent&) = delete;
    explicit operator bool() const noexcept { return valid_; }
    SolveOrigin origin() const noexcept { return origin_; }
    u64 frame() const noexcept { return frame_; }

private:
    UserIntent() noexcept = default;   // invalid: no input this frame
    UserIntent(SolveOrigin o, u64 f) noexcept : origin_(o), frame_(f), valid_(true) {}
    SolveOrigin origin_ = SolveOrigin::Menu;
    u64 frame_ = 0;
    bool valid_ = false;
    friend UserIntent kit::ActionMenuItem(const ui::UserText&, const ui::UserText&);
    friend UserIntent kit::ActionButton(const ui::UserText&, const ui::UserText&);
    friend UserIntent keymap_chord_pressed(Command);
    friend UserIntent palette_accepted(const PaletteEntry&);
    friend UserIntent echo::agent::agent_intent_for_request();
    friend struct echo::ui::testing::UserIntentTestAccess;
};

// "" when `i` may start a solve now, else the refusal text. run_solve_lighting_command's first statement.
std::string intent_refusal(const UserIntent& i);

}  // namespace echo::shell
