// What a page still holds back from the map: typed text, a picture still being painted. Save, Play, Export and the question
// before the map closes all go through here.
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace echo::shell {

struct Shell;

struct PageWork {
    bool        (*waiting)(Shell&){};   // asked every frame
    std::string (*keep)(Shell&){};      // puts it in the map as an undo step; why it can't, "" when it did. Null: it runs in
                                        // the background and lands by itself
};
struct PageWorkRegistration {
    explicit PageWorkRegistration(const PageWork&);
};

bool page_work_waiting(Shell&);
bool page_work_running(Shell&);   // some of it is still being made in the background
// Puts what is ready in the map. False when some can't go in; the user has been told why, and it stays on its page.
bool keep_page_work(Shell&);
void keep_page_work_for_autosave(Shell&);   // the same, and no word about what can't
// Runs `then` once nothing is running in the background: now, or some frames from now behind a small window that says so.
// Its Cancel, or another map, drops `then`.
void after_page_work(Shell&, std::function<void(Shell&)> then);
void tick_page_work(Shell&);   // every frame

// Presses the front page's own bar button, "delete" or "duplicate". Nothing happens when its bar has none or it is grey.
void press_page_button(Shell&, std::string_view name);

}  // namespace echo::shell
