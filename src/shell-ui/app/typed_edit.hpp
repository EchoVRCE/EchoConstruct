#pragma once
// Typing in the kit's number and text boxes. A typed number reaches the caller once, when the box is left, so one edit
// is one undo step; a drag still changes it live. Esc keeps the old value. Defined in ui_kit.cpp.

#include <cstddef>

#include <imgui.h>

#include "kit_text.hpp"

namespace echo::shell::kit {

namespace detail {
class TypedNumber {
public:
    TypedNumber(const char* label, void* value, std::size_t bytes);
    void* shown() const { return shown_; }   // what the box edits: the typed value while typing, else the caller's
    bool  finish(bool changed);              // right after the box; true when the caller's value changed

private:
    ImGuiID     key_;
    void*       value_;
    void*       shown_;
    std::size_t bytes_;
};
void note_text_box();   // right after a text box: remembers it while the user types in it
}  // namespace detail

std::size_t data_type_size(ImGuiDataType type);

template <class Draw>
bool typed_number(const char* label, void* value, std::size_t bytes, Draw&& draw) {
    detail::TypedNumber number(label, value, bytes);
    return number.finish(draw(number.shown()));
}

template <class Draw>
bool text_box(Draw&& draw) {
    const bool result = draw();
    detail::note_text_box();
    return result;
}

// A name or value box. True once, when an edit is final: Enter, Tab or a click anywhere else, but not Esc. The first
// click selects everything.
bool CommitText(const ui::UserLabel& label, char* buf, std::size_t cap, OptText hint = nullptr, ImGuiInputTextFlags flags = 0);

// Call around ImGui::NewFrame. A click outside the box being typed in, or Ctrl+S, first ends the edit for one frame and
// acts in the next, so the value is kept by the object it was typed for.
void before_new_frame();
void after_new_frame();

bool finish_typing();   // ends the edit in the next frame, keeping it; false when nothing is being typed
// Forgets text being typed in the current window: what its boxes show has changed under them.
void drop_typing();

}  // namespace echo::shell::kit
