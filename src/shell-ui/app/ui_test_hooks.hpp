// Opening popups and modals from a selftest (UI_DESIGN §7.1 "Test hooks"). Each BeginPopupModal / BeginPopup /
// BeginPopupContext* site that a selftest must reach has one ECHO_TEST_OPEN(id) line right before it, in the same
// ID scope. A request no site takes within kRequestFrames frames is reported, so a mistyped, misplaced or deleted
// site can't pass. Without ECHO_UI_TEST_HOOKS none of this exists and the line compiles to nothing.
#pragma once

#ifdef IMGUI_ENABLE_TEST_ENGINE

namespace echo::shell::ui_test {

inline constexpr int kMaxRequests = 8;
inline constexpr int kRequestFrames = 3;

void open_modal_for_test(const char* title);   // the next frame's site opens this BeginPopupModal
void open_popup_for_test(const char* id);      // the same for BeginPopup / BeginPopupContext* ids
bool take_open_request(const char* id);        // true once, at the site that owns the id

void end_frame();                               // call once per frame: ages the pending requests
// The id of a request no site took within kRequestFrames frames (it is dropped), else nullptr. Call until nullptr.
const char* take_unconsumed();
// False when kMaxRequests requests were already pending (the request is refused, not dropped later).
bool last_request_accepted();

}  // namespace echo::shell::ui_test

#define ECHO_TEST_OPEN(id)                                                         \
    do {                                                                           \
        if (::echo::shell::ui_test::take_open_request(id)) ImGui::OpenPopup(id);   \
    } while (0)

#else

#define ECHO_TEST_OPEN(id) ((void)0)

#endif
