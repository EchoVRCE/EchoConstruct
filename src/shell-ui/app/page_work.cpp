#include "page_work.hpp"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include <imgui.h>

#include <ui/session.hpp>
#include <ui/shell_layout.hpp>

#include "kit_imgui.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

constexpr const char* kWindow = "page_work";
constexpr const char* kPopup = "One moment";   // the old layout has no such window
constexpr double      kShowAfter = 0.2;        // a wait shorter than this shows nothing

std::vector<PageWork>& all_work() {
    static std::vector<PageWork> all;
    return all;
}

struct Wait {
    std::function<void(Shell&)> then;
    u64                         map{};
    double                      since{};
    bool                        shown{};
};
std::optional<Wait> g_wait;

void draw_line(Shell&) {
    kit::TextWrapped("An object is still being read from its level, or a picture is still being painted. The editor goes on by itself as soon as it's done.");
}

void draw_cancel(Shell& s) {
    if (!kit::Button("Cancel")) return;
    g_wait.reset();
    close_window(s);
}

const WindowRegistration kWaitWindow{{.id = kWindow, .title = "One moment", .size = {420, 0}, .body = draw_line, .footer = draw_cancel}};

void draw_popup(Shell& s) {
    if (g_wait && g_wait->shown && !ImGui::IsPopupOpen(kPopup)) ImGui::OpenPopup(kPopup);
    ImGui::SetNextWindowSize(ImVec2(px(420), 0));
    if (!kit::BeginPopupModal(kit::label(kPopup), nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) return;
    if (g_wait) {
        draw_line(s);
        draw_cancel(s);
    }
    if (!g_wait) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

}  // namespace

PageWorkRegistration::PageWorkRegistration(const PageWork& work) { all_work().push_back(work); }

bool page_work_waiting(Shell& s) {
    return std::ranges::any_of(all_work(), [&s](const PageWork& work) { return work.waiting(s); });
}

bool page_work_running(Shell& s) {
    return std::ranges::any_of(all_work(), [&s](const PageWork& work) { return work.keep == nullptr && work.waiting(s); });
}

bool keep_page_work(Shell& s) {
    bool kept = true;
    for (const PageWork& work : all_work()) {
        const std::string why = work.keep != nullptr && work.waiting(s) ? work.keep(s) : std::string();
        if (why.empty()) continue;
        kept = false;
        log(s, LogLevel::Warning, why);
        if (new_layout()) error_message(s, why);
    }
    return kept;
}

void keep_page_work_for_autosave(Shell& s) {
    for (const PageWork& work : all_work()) {
        if (work.keep != nullptr && work.waiting(s)) (void)work.keep(s);
    }
}

void after_page_work(Shell& s, std::function<void(Shell&)> then) {
    if (!page_work_running(s)) {
        g_wait.reset();
        return then(s);
    }
    g_wait = Wait{std::move(then), s.session().generation(), ImGui::GetTime(), g_wait && g_wait->shown};
}

void tick_page_work(Shell& s) {
    if (g_wait) {
        const bool cancelled = new_layout() && g_wait->shown && !window_is_open(kWindow);   // Esc or the X
        if (cancelled || g_wait->map != s.session().generation()) {
            if (!cancelled && g_wait->shown) close_window(s);
            g_wait.reset();
        } else if (!page_work_running(s)) {
            const Wait done = std::move(*g_wait);
            g_wait.reset();
            if (done.shown) close_window(s);
            done.then(s);
        } else if (!g_wait->shown && ImGui::GetTime() - g_wait->since > kShowAfter) {
            g_wait->shown = true;
            if (new_layout()) open_window(s, kWindow);
        }
    }
    if (!new_layout()) draw_popup(s);
}

}  // namespace echo::shell
